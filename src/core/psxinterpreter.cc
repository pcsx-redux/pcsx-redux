/***************************************************************************
 *   Copyright (C) 2023 PCSX-Redux authors                                 *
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

#include "core/psxinterpreter.h"

#include "core/callprofiler.h"
#include "core/callstacks.h"
#include "core/cputrace.h"
#include "core/debug.h"
#include "core/disr3000a.h"
#include "core/gte.h"
#include "core/pgxp_cpu.h"
#include "core/pgxp_debug.h"
#include "core/pgxp_gte.h"
#include "core/psxemulator.h"
#include "core/r3000a.h"
#include "core/sio.h"
#include "tracy/Tracy.hpp"
#ifdef DYNAREC_WASM
#include "core/DynaRec_wasm/jit.h"
#endif

/*********************************************************
 * Arithmetic with immediate operand                      *
 * Format:  OP rt, rs, immediate                          *
 *********************************************************/
void InterpretedCPU::psxADDI(uint32_t code) {
    const auto rs = _rRs_;
    const auto imm = _Imm_;
    uint32_t res = rs + imm;

    bool overflow = ((rs ^ res) & (imm ^ res)) >> 31;  // fast signed overflow calculation algorithm
    if (overflow) {                                    // if an overflow occurs, throw an exception
        m_regs.pc.raw() -= 4;
        PCSX::g_system->log(PCSX::LogClass::CPU, _("Signed overflow in ADDI instruction from 0x%08x!\n"), m_regs.pc);
        exception(Exception::ArithmeticOverflow, m_inDelaySlot);
        return;
    }

    if (_Rt_ == 29) {
        if (_Rs_ == 29) {
            PCSX::g_emulator->m_callStacks->offsetSP(rs, imm);
        } else {
            PCSX::g_emulator->m_callStacks->setSP(rs, res);
        }
    }

    if (_Rt_ != 0) {
        maybeCancelDelayedLoad(_Rt_);
        _rRt_ = res;
    }
}

void InterpretedCPU::psxADDIU(uint32_t code) {
    if (!_Rt_) return;
    maybeCancelDelayedLoad(_Rt_);
    uint32_t newValue = _rRs_ + _Imm_;
    if (_Rt_ == 29) {
        if (_Rs_ == 29) {
            PCSX::g_emulator->m_callStacks->offsetSP(_rRt_, _Imm_);
        } else {
            PCSX::g_emulator->m_callStacks->setSP(_rRt_, newValue);
        }
    }

    _rRt_ = newValue;
}  // Rt = Rs + Im
void InterpretedCPU::psxANDI(uint32_t code) {
    if (!_Rt_) return;
    maybeCancelDelayedLoad(_Rt_);
    uint32_t newValue = _rRs_ & _ImmU_;
    if (_Rt_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRt_, newValue);
    }
    _rRt_ = newValue;
}  // Rt = Rs And Im
void InterpretedCPU::psxORI(uint32_t code) {
    if (!_Rt_) return;
    maybeCancelDelayedLoad(_Rt_);
    uint32_t newValue = _rRs_ | _ImmU_;
    if (_Rt_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRt_, newValue);
    }
    _rRt_ = newValue;
}  // Rt = Rs Or  Im
void InterpretedCPU::psxXORI(uint32_t code) {
    if (!_Rt_) return;
    maybeCancelDelayedLoad(_Rt_);
    uint32_t newValue = _rRs_ ^ _ImmU_;
    if (_Rt_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRt_, newValue);
    }
    _rRt_ = newValue;
}  // Rt = Rs Xor Im
void InterpretedCPU::psxSLTI(uint32_t code) {
    if (!_Rt_) return;
    maybeCancelDelayedLoad(_Rt_);
    uint32_t newValue = int32_t(_rRs_) < _Imm_;
    if (_Rt_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRt_, newValue);
    }
    _rRt_ = newValue;
}  // Rt = Rs < Im              (Signed)
void InterpretedCPU::psxSLTIU(uint32_t code) {
    if (!_Rt_) return;
    maybeCancelDelayedLoad(_Rt_);
    uint32_t newValue = _rRs_ < ((uint32_t)_Imm_);
    if (_Rt_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRt_, newValue);
    }
    _rRt_ = newValue;
}  // Rt = Rs < Im              (Unsigned)

/*********************************************************
 * Register arithmetic                                    *
 * Format:  OP rd, rs, rt                                 *
 *********************************************************/
void InterpretedCPU::psxADD(uint32_t code) {
    const auto rs = _rRs_;
    const auto rt = _rRt_;
    uint32_t res = rs + rt;
    bool overflow = ((rs ^ res) & (rt ^ res)) >> 31;  // fast signed overflow calculation algorithm
    if (overflow) {                                   // if an overflow occurs, throw an exception
        m_regs.pc.raw() -= 4;
        PCSX::g_system->log(PCSX::LogClass::CPU, _("Signed overflow in ADD instruction from 0x%08x!\n"), m_regs.pc);
        exception(Exception::ArithmeticOverflow, m_inDelaySlot);
        return;
    }

    if (_Rd_ == 29) {
        if ((_Rs_ == 29) || (_Rt_ == 29)) {
            PCSX::g_emulator->m_callStacks->offsetSP(_rRd_, res - _rRd_);
        } else {
            PCSX::g_emulator->m_callStacks->setSP(_rRd_, res);
        }
    }

    if (_Rd_ != 0) {
        maybeCancelDelayedLoad(_Rd_);
        _rRd_ = res;
    }
}

void InterpretedCPU::psxADDU(uint32_t code) {
    if (!_Rd_) return;
    maybeCancelDelayedLoad(_Rd_);
    uint32_t res = _rRs_ + _rRt_;
    if (_Rd_ == 29) {
        if ((_Rs_ == 29) || (_Rt_ == 29)) {
            PCSX::g_emulator->m_callStacks->offsetSP(_rRd_, res - _rRd_);
        } else {
            PCSX::g_emulator->m_callStacks->setSP(_rRd_, res);
        }
    }
    _rRd_ = res;
}  // Rd = Rs + Rt
void InterpretedCPU::psxSUB(uint32_t code) {
    const auto rs = _rRs_;
    const auto rt = _rRt_;
    uint32_t res = rs - rt;
    bool overflow = ((rs ^ res) & (~rt ^ res)) >> 31;  // fast signed overflow calculation algorithm
    if (overflow) {                                    // if an overflow occurs, throw an exception
        m_regs.pc.raw() -= 4;
        PCSX::g_system->log(PCSX::LogClass::CPU, _("Signed overflow in SUB instruction from 0x%08x!\n"), m_regs.pc);
        exception(Exception::ArithmeticOverflow, m_inDelaySlot);
        return;
    }

    if (_Rd_ == 29) {
        if (_Rs_ == 29) {
            PCSX::g_emulator->m_callStacks->offsetSP(_rRd_, res - _rRd_);
        } else {
            PCSX::g_emulator->m_callStacks->setSP(_rRd_, res);
        }
    }

    if (_Rd_ != 0) {
        maybeCancelDelayedLoad(_Rd_);
        _rRd_ = res;
    }
}  // Rd = Rs - Rt              (Exception on Integer Overflow)
void InterpretedCPU::psxSUBU(uint32_t code) {
    if (!_Rd_) return;
    maybeCancelDelayedLoad(_Rd_);
    uint32_t res = _rRs_ - _rRt_;
    if (_Rd_ == 29) {
        if (_Rs_ == 29) {
            PCSX::g_emulator->m_callStacks->offsetSP(_rRd_, res - _rRd_);
        } else {
            PCSX::g_emulator->m_callStacks->setSP(_rRd_, res);
        }
    }
    _rRd_ = res;
}  // Rd = Rs - Rt
void InterpretedCPU::psxAND(uint32_t code) {
    if (!_Rd_) return;
    maybeCancelDelayedLoad(_Rd_);
    uint32_t newValue = _rRs_ & _rRt_;
    if (_Rd_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRd_, newValue);
    }
    _rRd_ = newValue;
}  // Rd = Rs And Rt
void InterpretedCPU::psxOR(uint32_t code) {
    if (!_Rd_) return;
    maybeCancelDelayedLoad(_Rd_);
    uint32_t newValue = _rRs_ | _rRt_;
    if (_Rd_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRd_, newValue);
    }
    _rRd_ = newValue;
}  // Rd = Rs Or  Rt
void InterpretedCPU::psxXOR(uint32_t code) {
    if (!_Rd_) return;
    maybeCancelDelayedLoad(_Rd_);
    uint32_t newValue = _rRs_ ^ _rRt_;
    if (_Rd_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRd_, newValue);
    }
    _rRd_ = newValue;
}  // Rd = Rs Xor Rt
void InterpretedCPU::psxNOR(uint32_t code) {
    if (!_Rd_) return;
    maybeCancelDelayedLoad(_Rd_);
    uint32_t newValue = ~(_rRs_ | _rRt_);
    if (_Rd_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRd_, newValue);
    }
    _rRd_ = newValue;
}  // Rd = Rs Nor Rt
void InterpretedCPU::psxSLT(uint32_t code) {
    if (!_Rd_) return;
    maybeCancelDelayedLoad(_Rd_);
    uint32_t newValue = int32_t(_rRs_) < int32_t(_rRt_);
    if (_Rd_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRd_, newValue);
    }
    _rRd_ = newValue;
}  // Rd = Rs < Rt              (Signed)
void InterpretedCPU::psxSLTU(uint32_t code) {
    if (!_Rd_) return;
    maybeCancelDelayedLoad(_Rd_);
    uint32_t newValue = _rRs_ < _rRt_;
    if (_Rd_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRd_, newValue);
    }
    _rRd_ = newValue;
}  // Rd = Rs < Rt              (Unsigned)

/*********************************************************
 * Register mult/div & Register trap logic                *
 * Format:  OP rs, rt                                     *
 *********************************************************/
void InterpretedCPU::psxDIV(uint32_t code) {
    muldivStart(c_divLatency);
    if (_rRt_ == 0) {
        _rHi_ = _rRs_;
        if (_rRs_ & 0x80000000) {
            _rLo_ = 1;
        } else {
            _rLo_ = 0xFFFFFFFF;
        }
    } else if (_rRs_ == 0x80000000 && _rRt_ == 0xFFFFFFFF) {
        _rLo_ = 0x80000000;
        _rHi_ = 0;
    } else {
        _rLo_ = (int32_t)_rRs_ / (int32_t)_rRt_;
        _rHi_ = (int32_t)_rRs_ % (int32_t)_rRt_;
    }
}

void InterpretedCPU::psxDIVU(uint32_t code) {
    muldivStart(c_divLatency);
    if (_rRt_ != 0) {
        _rLo_ = _rRs_ / _rRt_;
        _rHi_ = _rRs_ % _rRt_;
    } else {
        _rLo_ = 0xffffffff;
        _rHi_ = _rRs_;
    }
}

void InterpretedCPU::psxMULT(uint32_t code) {
    muldivStart(multLatency(_rRs_, true));
    uint64_t res = (int64_t)(int32_t)_rRs_ * (int64_t)(int32_t)_rRt_;

    m_regs.GPR.n.lo = (uint32_t)(res & 0xffffffff);
    m_regs.GPR.n.hi = (uint32_t)((res >> 32) & 0xffffffff);
}

void InterpretedCPU::psxMULTU(uint32_t code) {
    muldivStart(multLatency(_rRs_, false));
    uint64_t res = (uint64_t)_rRs_ * (uint64_t)_rRt_;

    m_regs.GPR.n.lo = (uint32_t)(res & 0xffffffff);
    m_regs.GPR.n.hi = (uint32_t)((res >> 32) & 0xffffffff);
}

/*********************************************************
 * Register branch logic                                  *
 * Format:  OP rs, offset                                 *
 *********************************************************/
#define RepZBranchi32(op)                \
    markBranch();                        \
    if (int32_t(_rRs_) op 0) {           \
        doBranch(_BranchTarget_, false); \
    }
#define RepZBranchLinki32(op)                                            \
    {                                                                    \
        uint32_t ra = branchBase() + 4;                                  \
        markBranch();                                                    \
        if ((int32_t)_rRs_ op 0) {                                       \
            uint32_t sp = m_regs.GPR.n.sp;                               \
            uint32_t target = _BranchTarget_;                            \
            doBranch(target, true);                                      \
            PCSX::g_emulator->m_callStacks->potentialRA(ra, sp, target); \
        }                                                                \
        m_regs.GPR.r[31] = ra;                                           \
        maybeCancelDelayedLoad(31);                                      \
    }

void InterpretedCPU::psxBGEZ(uint32_t code) { RepZBranchi32(>=) }         // Branch if Rs >= 0
void InterpretedCPU::psxBGEZAL(uint32_t code) { RepZBranchLinki32(>=); }  // Branch if Rs >= 0 and link
void InterpretedCPU::psxBGTZ(uint32_t code) { RepZBranchi32(>) }          // Branch if Rs >  0
void InterpretedCPU::psxBLEZ(uint32_t code) { RepZBranchi32(<=) }         // Branch if Rs <= 0
void InterpretedCPU::psxBLTZ(uint32_t code) { RepZBranchi32(<) }          // Branch if Rs <  0
void InterpretedCPU::psxBLTZAL(uint32_t code) { RepZBranchLinki32(<); }   // Branch if Rs <  0 and link
/*********************************************************
 * Shift arithmetic with constant shift                   *
 * Format:  OP rd, rt, sa                                 *
 *********************************************************/
void InterpretedCPU::psxSLL(uint32_t code) {
    if (!_Rd_) return;
    maybeCancelDelayedLoad(_Rd_);
    uint32_t newValue = _rRt_ << _Sa_;
    if (_Rd_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRd_, newValue);
    }
    _rRd_ = newValue;
}  // Rd = Rt << sa
void InterpretedCPU::psxSRA(uint32_t code) {
    if (!_Rd_) return;
    maybeCancelDelayedLoad(_Rd_);
    uint32_t newValue = int32_t(_rRt_) >> _Sa_;
    if (_Rd_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRd_, newValue);
    }
    _rRd_ = newValue;
}  // Rd = Rt >> sa (arithmetic)
void InterpretedCPU::psxSRL(uint32_t code) {
    if (!_Rd_) return;
    maybeCancelDelayedLoad(_Rd_);
    uint32_t newValue = _rRt_ >> _Sa_;
    if (_Rd_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRd_, newValue);
    }
    _rRd_ = newValue;
}  // Rd = Rt >> sa (logical)

/*********************************************************
 * Shift arithmetic with variant register shift           *
 * Format:  OP rd, rt, rs                                 *
 *********************************************************/
void InterpretedCPU::psxSLLV(uint32_t code) {
    if (!_Rd_) return;
    maybeCancelDelayedLoad(_Rd_);
    uint32_t newValue = _rRt_ << (_rRs_ & 0x1f);
    if (_Rd_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRd_, newValue);
    }
    _rRd_ = newValue;
}  // Rd = Rt << rs
void InterpretedCPU::psxSRAV(uint32_t code) {
    if (!_Rd_) return;
    maybeCancelDelayedLoad(_Rd_);
    uint32_t newValue = int32_t(_rRt_) >> (_rRs_ & 0x1f);
    if (_Rd_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRd_, newValue);
    }
    _rRd_ = newValue;
}  // Rd = Rt >> rs (arithmetic)
void InterpretedCPU::psxSRLV(uint32_t code) {
    if (!_Rd_) return;
    maybeCancelDelayedLoad(_Rd_);
    uint32_t newValue = _rRt_ >> (_rRs_ & 0x1f);
    if (_Rd_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRd_, newValue);
    }
    _rRd_ = newValue;
}  // Rd = Rt >> rs (logical)

/*********************************************************
 * Load higher 16 bits of the first word in GPR with imm  *
 * Format:  OP rt, immediate                              *
 *********************************************************/
void InterpretedCPU::psxLUI(uint32_t code) {
    if (!_Rt_) return;
    maybeCancelDelayedLoad(_Rt_);
    uint32_t newValue = _ImmLU_;
    if (_Rt_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRt_, newValue);
    }
    _rRt_ = newValue;
}  // Upper halfword of Rt = Im

/*********************************************************
 * Move from HI/LO to GPR                                 *
 * Format:  OP rd                                         *
 *********************************************************/
void InterpretedCPU::psxMFHI(uint32_t code) {
    muldivStall();
    if (!_Rd_) return;
    maybeCancelDelayedLoad(_Rd_);
    uint32_t newValue = _rHi_;
    if (_Rd_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRd_, newValue);
    }
    _rRd_ = newValue;
}  // Rd = Hi
void InterpretedCPU::psxMFLO(uint32_t code) {
    muldivStall();
    if (!_Rd_) return;
    maybeCancelDelayedLoad(_Rd_);
    uint32_t newValue = _rLo_;
    if (_Rd_ == 29) {
        PCSX::g_emulator->m_callStacks->setSP(_rRd_, newValue);
    }
    _rRd_ = newValue;
}  // Rd = Lo

/*********************************************************
 * Move to GPR to HI/LO & Register jump                   *
 * Format:  OP rs                                         *
 *********************************************************/
void InterpretedCPU::psxMTHI(uint32_t code) {
    muldivCancel();
    _rHi_ = _rRs_;  // Hi = Rs
}
void InterpretedCPU::psxMTLO(uint32_t code) {
    muldivCancel();
    _rLo_ = _rRs_;  // Lo = Rs
}

/*********************************************************
 * Special purpose instructions                           *
 * Format:  OP                                            *
 *********************************************************/
void InterpretedCPU::psxBREAK(uint32_t code) {
    m_regs.pc.raw() -= 4;
    exception(Exception::Break, m_inDelaySlot);
}

void InterpretedCPU::psxSYSCALL(uint32_t code) {
    m_regs.pc.raw() -= 4;
    exception(Exception::Syscall, m_inDelaySlot);
}

void InterpretedCPU::psxRFE(uint32_t code) {
    //  PCSX::g_system->log(PCSX::LogClass::CPU, "psxRFE\n");
    m_inISR = false;
    m_regs.CP0.n.Status = (m_regs.CP0.n.Status & 0xfffffff0) | ((m_regs.CP0.n.Status & 0x3c) >> 2);
    psxTestSWInts();
}

/*********************************************************
 * Register branch logic                                  *
 * Format:  OP rs, rt, offset                             *
 *********************************************************/
#define RepBranchi32(op) \
    markBranch();        \
    if ((int32_t)_rRs_ op(int32_t) _rRt_) doBranch(_BranchTarget_, false);

void InterpretedCPU::psxBEQ(uint32_t code) { RepBranchi32(==) }  // Branch if Rs == Rt
void InterpretedCPU::psxBNE(uint32_t code) { RepBranchi32(!=) }  // Branch if Rs != Rt

/*********************************************************
 * Jump to target                                         *
 * Format:  OP target                                     *
 *********************************************************/
void InterpretedCPU::psxJ(uint32_t code) { doBranch(_JumpTarget_, false); }
void InterpretedCPU::psxJAL(uint32_t code) {
    maybeCancelDelayedLoad(31);
    uint32_t ra = branchBase() + 4;
    m_regs.GPR.r[31] = ra;
    uint32_t target = _JumpTarget_;
    doBranch(target, true);
    PCSX::g_emulator->m_callStacks->potentialRA(ra, m_regs.GPR.n.sp, target);
}

/*********************************************************
 * Register jump                                          *
 * Format:  OP rs, rd                                     *
 *********************************************************/
void InterpretedCPU::psxJR(uint32_t code) {
    // if the jump is unaligned, throw an exception and return
    if (_rRs_ & 3) {
        m_regs.pc.raw() -= 4;
        PCSX::g_system->log(PCSX::LogClass::CPU, _("Attempted unaligned JR to 0x%08x from 0x%08x, firing exception!\n"),
                            _rRs_, m_regs.pc);
        m_regs.CP0.n.BadVAddr = _rRs_;
        exception(Exception::LoadAddressError, m_inDelaySlot);
        return;
    }

    doBranch(_rRs_, false);
}

void InterpretedCPU::psxJALR(uint32_t code) {
    uint32_t temp = _rRs_;
    if (_Rd_) {
        maybeCancelDelayedLoad(_Rd_);
        uint32_t ra = branchBase() + 4;
        _rRd_ = ra;
        if (_Rd_ == 31) {
            PCSX::g_emulator->m_callStacks->potentialRA(ra, m_regs.GPR.n.sp, temp);
        }
    }

    // if the address is unaligned, throw an exception and return
    if (temp & 3) {
        // TODO: is Rd modified in this case?
        m_regs.pc.raw() -= 4;
        PCSX::g_system->log(PCSX::LogClass::CPU,
                            _("Attempted unaligned JALR to 0x%08x from 0x%08x, firing exception!\n"), temp, m_regs.pc);
        m_regs.CP0.n.BadVAddr = temp;
        exception(Exception::LoadAddressError, m_inDelaySlot);
        return;
    }

    doBranch(temp, true);
}

/*********************************************************
 * Load and store for GPR                                 *
 * Format:  OP rt, offset(base)                           *
 *********************************************************/

#define _oB_ (_rRs_ + _Imm_)

// In user mode (SR.KUc set), a load or store above 80000000h raises an address error, with BadVAddr set to the
// address.
bool InterpretedCPU::userAddressError(uint32_t addr, Exception e) {
    if (!(m_regs.CP0.n.Status & 2) || !(addr & 0x80000000)) [[likely]] {
        return false;
    }
    m_regs.pc.raw() -= 4;
    m_regs.CP0.n.BadVAddr = addr;
    exception(e, m_inDelaySlot);
    return true;
}

// Run instead of the instruction when user mode fetches above 80000000h: EPC and BadVAddr are the fetch address.
void InterpretedCPU::psxUserFetchError(uint32_t code) {
    m_regs.pc.raw() -= 4;
    m_regs.CP0.n.BadVAddr = m_regs.pc;
    exception(Exception::LoadAddressError, m_inDelaySlot);
}

void InterpretedCPU::psxLB(uint32_t code) {
    if (userAddressError(_oB_, Exception::LoadAddressError)) return;
    // load delay = 1 latency
    armBusError();
    const int32_t value = (int8_t)PCSX::g_emulator->m_mem->read8(_oB_);
    if (busError()) return;
    if (_Rt_) {
        maybeCancelDelayedLoad(_Rt_);
        delayedLoadRef<int32_t>(_Rt_) = value;
    }
}

void InterpretedCPU::psxLBU(uint32_t code) {
    if (userAddressError(_oB_, Exception::LoadAddressError)) return;
    // load delay = 1 latency
    armBusError();
    const uint32_t value = PCSX::g_emulator->m_mem->read8(_oB_);
    if (busError()) return;
    if (_Rt_) {
        maybeCancelDelayedLoad(_Rt_);
        delayedLoadRef(_Rt_) = value;
    }
}

void InterpretedCPU::psxLH(uint32_t code) {
    if (userAddressError(_oB_, Exception::LoadAddressError)) return;
    // load delay = 1 latency
    if (_oB_ & 1) {
        m_regs.pc.raw() -= 4;
        PCSX::g_system->log(PCSX::LogClass::CPU, _("Unaligned address 0x%08x in LH from 0x%08x\n"), _oB_, m_regs.pc);
        m_regs.CP0.n.BadVAddr = _oB_;
        exception(Exception::LoadAddressError, m_inDelaySlot);
        return;
    }

    armBusError();
    const int32_t value = (short)PCSX::g_emulator->m_mem->read16(_oB_);
    if (busError()) return;
    if (_Rt_) {
        maybeCancelDelayedLoad(_Rt_);
        delayedLoadRef<int32_t>(_Rt_) = value;
    }
}

void InterpretedCPU::psxLHU(uint32_t code) {
    if (userAddressError(_oB_, Exception::LoadAddressError)) return;
    // load delay = 1 latency
    if (_oB_ & 1) {
        m_regs.pc.raw() -= 4;
        PCSX::g_system->log(PCSX::LogClass::CPU, _("Unaligned address 0x%08x in LHU from 0x%08x\n"), _oB_, m_regs.pc);
        m_regs.CP0.n.BadVAddr = _oB_;
        exception(Exception::LoadAddressError, m_inDelaySlot);
        return;
    }

    armBusError();
    const uint32_t value = PCSX::g_emulator->m_mem->read16(_oB_);
    if (busError()) return;
    if (_Rt_) {
        maybeCancelDelayedLoad(_Rt_);
        delayedLoadRef(_Rt_) = value;
    }
}

void InterpretedCPU::psxLW(uint32_t code) {
    if (userAddressError(_oB_, Exception::LoadAddressError)) return;
    // load delay = 1 latency
    if (_oB_ & 3) {
        m_regs.pc.raw() -= 4;
        PCSX::g_system->log(PCSX::LogClass::CPU, _("Unaligned address 0x%08x in LW from 0x%08x\n"), _oB_, m_regs.pc);
        m_regs.CP0.n.BadVAddr = _oB_;
        exception(Exception::LoadAddressError, m_inDelaySlot);
        return;
    }

    armBusError();
    uint32_t val = PCSX::g_emulator->m_mem->read32(_oB_);
    if (busError()) return;
    if (_Rt_) {
        maybeCancelDelayedLoad(_Rt_);
        switch (_Rt_) {
            case 29:
                PCSX::g_emulator->m_callStacks->setSP(m_regs.GPR.n.sp, val);
                break;
            case 31:
                if (_Rs_ == 29) {
                    PCSX::g_emulator->m_callStacks->loadRA(_oB_);
                }
                break;
        }
        delayedLoadRef(_Rt_) = val;
    }
}

void InterpretedCPU::psxLWL(uint32_t code) {
    if (userAddressError(_oB_, Exception::LoadAddressError)) return;
    uint32_t addr = _oB_;
    uint32_t shift = addr & 3;
    armBusError();
    uint32_t mem = PCSX::g_emulator->m_mem->read32Masked(addr & ~3, PCSX::Memory::leftByteMask(addr));
    if (busError()) return;

    // load delay = 1 latency
    if (!_Rt_) return;
    mergeUnalignedLoad(_Rt_, LWL_MASK[shift], mem << LWL_SHIFT[shift]);

    /*
    Mem = 1234.  Reg = abcd
    0   4bcd   (mem << 24) | (reg & 0x00ffffff)
    1   34cd   (mem << 16) | (reg & 0x0000ffff)
    2   234d   (mem <<  8) | (reg & 0x000000ff)
    3   1234   (mem      ) | (reg & 0x00000000)
    */
}

void InterpretedCPU::psxLWR(uint32_t code) {
    if (userAddressError(_oB_, Exception::LoadAddressError)) return;
    uint32_t addr = _oB_;
    uint32_t shift = addr & 3;
    armBusError();
    uint32_t mem = PCSX::g_emulator->m_mem->read32Masked(addr & ~3, PCSX::Memory::rightByteMask(addr));
    if (busError()) return;

    // load delay = 1 latency
    if (!_Rt_) return;
    mergeUnalignedLoad(_Rt_, LWR_MASK[shift], mem >> LWR_SHIFT[shift]);

    /*
    Mem = 1234.  Reg = abcd
    0   1234   (mem      ) | (reg & 0x00000000)
    1   a123   (mem >>  8) | (reg & 0xff000000)
    2   ab12   (mem >> 16) | (reg & 0xffff0000)
    3   abc1   (mem >> 24) | (reg & 0xffffff00)
    */
}

void InterpretedCPU::psxSB(uint32_t code) {
    if (userAddressError(_oB_, Exception::StoreAddressError)) return;
    armBusError();
    PCSX::g_emulator->m_mem->write8(_oB_, _rRt_);
    busError();
}
void InterpretedCPU::psxSH(uint32_t code) {
    if (userAddressError(_oB_, Exception::StoreAddressError)) return;
    if (_oB_ & 1) {
        m_regs.pc.raw() -= 4;
        PCSX::g_system->log(PCSX::LogClass::CPU, _("Unaligned address 0x%08x in SH from 0x%08x\n"), _oB_, m_regs.pc);
        m_regs.CP0.n.BadVAddr = _oB_;
        exception(Exception::StoreAddressError, m_inDelaySlot);
        return;
    }
    armBusError();
    PCSX::g_emulator->m_mem->write16(_oB_, _rRt_);
    busError();
}

void InterpretedCPU::psxSW(uint32_t code) {
    if (userAddressError(_oB_, Exception::StoreAddressError)) return;
    if (_oB_ & 3) {
        m_regs.pc.raw() -= 4;
        PCSX::g_system->log(PCSX::LogClass::CPU, _("Unaligned address 0x%08x in SW from 0x%08x\n"), _oB_, m_regs.pc);
        m_regs.CP0.n.BadVAddr = _oB_;
        exception(Exception::StoreAddressError, m_inDelaySlot);
        return;
    }
    if ((_Rt_ == 31) && (_Rs_ == 29)) {
        PCSX::g_emulator->m_callStacks->storeRA(_oB_, _rRt_);
    }
    armBusError();
    PCSX::g_emulator->m_mem->write32(_oB_, _rRt_);
    busError();
}

void InterpretedCPU::psxSWL(uint32_t code) {
    if (userAddressError(_oB_, Exception::StoreAddressError)) return;
    uint32_t addr = _oB_;
    uint32_t shift = addr & 3;
    addr ^= shift;
    // the preserved bytes aren't consumed, so msan doesn't check any of them. The read is the
    // emulator's own, not a guest access: the store alone decides a bus error, as for SW. A gap has
    // nothing to preserve unless a Lua read handler stands in for a device there; that handler
    // supplies the preserved bytes, since the Lua write path receives a whole word.
    auto& mem_ = *PCSX::g_emulator->m_mem;
    uint32_t mem = 0;
    if (!mem_.decodesBusError(addr)) {
        mem = mem_.read32Preserved(addr);
    } else if (mem_.luaHandlesUnknown(false)) {
        // Armed, a gap read goes to the Lua handler alone, never to the scratchpad or I/O behind it.
        armBusError();
        mem = mem_.read32Preserved(addr);
    }

    armBusError();
    PCSX::g_emulator->m_mem->write32Masked(addr, ((_rRt_) >> SWL_SHIFT[shift]) | (mem & SWL_MASK[shift]),
                                           PCSX::Memory::leftByteMask(shift));
    busError();
    /*
    Mem = 1234.  Reg = abcd
    0   123a   (reg >> 24) | (mem & 0xffffff00)
    1   12ab   (reg >> 16) | (mem & 0xffff0000)
    2   1abc   (reg >>  8) | (mem & 0xff000000)
    3   abcd   (reg      ) | (mem & 0x00000000)
    */
}

void InterpretedCPU::psxSWR(uint32_t code) {
    if (userAddressError(_oB_, Exception::StoreAddressError)) return;
    uint32_t addr = _oB_;
    uint32_t shift = addr & 3;
    addr ^= shift;
    // the preserved bytes aren't consumed, so msan doesn't check any of them. The read is the
    // emulator's own, not a guest access: the store alone decides a bus error, as for SW. A gap has
    // nothing to preserve unless a Lua read handler stands in for a device there; that handler
    // supplies the preserved bytes, since the Lua write path receives a whole word.
    auto& mem_ = *PCSX::g_emulator->m_mem;
    uint32_t mem = 0;
    if (!mem_.decodesBusError(addr)) {
        mem = mem_.read32Preserved(addr);
    } else if (mem_.luaHandlesUnknown(false)) {
        // Armed, a gap read goes to the Lua handler alone, never to the scratchpad or I/O behind it.
        armBusError();
        mem = mem_.read32Preserved(addr);
    }

    armBusError();
    PCSX::g_emulator->m_mem->write32Masked(addr, ((_rRt_) << SWR_SHIFT[shift]) | (mem & SWR_MASK[shift]),
                                           PCSX::Memory::rightByteMask(shift));
    busError();

    /*
    Mem = 1234.  Reg = abcd
    0   abcd   (reg      ) | (mem & 0x00000000)
    1   bcd4   (reg <<  8) | (mem & 0x000000ff)
    2   cd34   (reg << 16) | (mem & 0x0000ffff)
    3   d234   (reg << 24) | (mem & 0x00ffffff)
    */
}

/*********************************************************
 * Moves between GPR and COPx                             *
 * Format:  OP rt, fs                                     *
 *********************************************************/
void InterpretedCPU::psxMFC0(uint32_t code) {
    // load delay = 1 latency
    if (!_Rt_) return;
    uint32_t value = m_regs.CP0.r[_Rd_];
    if (_Rd_ == 13) {
        // Cause bit 10 follows I_STAT & I_MASK, both ways, with no latch.
        auto& mem = PCSX::g_emulator->m_mem;
        const uint32_t pending =
            mem->readHardwareRegister<PCSX::Memory::ISTAT>() & mem->readHardwareRegister<PCSX::Memory::IMASK>() & 0x7ff;
        value = (value & ~0x400) | (pending ? 0x400 : 0);
    }
    maybeCancelDelayedLoad(_Rt_);
    delayedLoadRef<int32_t>(_Rt_) = (int)value;
}

void InterpretedCPU::psxTestSWInts() {
    if (m_regs.CP0.n.Cause & m_regs.CP0.n.Status & 0x0300 && m_regs.CP0.n.Status & 0x1) {
        if (m_inBranchSlot) {
            m_pendingSWInt = true;
            return;
        }
        exception(Exception::Interrupt, false);
    }
}

inline void InterpretedCPU::MTC0(int reg, uint32_t val) {
    //  PCSX::g_system->log(PCSX::LogClass::CPU, "MTC0 %d: %x\n", reg, val);
    switch (reg) {
        case 12:  // Status
            m_regs.CP0.n.Status = val & PCSX::c_cop0StatusWritableMask;
            psxTestSWInts();
            break;

        case 13:  // Cause
            m_regs.CP0.n.Cause = (m_regs.CP0.n.Cause & ~0x300) | (val & 0x300);
            psxTestSWInts();
            break;

        default:
            m_regs.CP0.r[reg] = val;
            break;
    }
}

void InterpretedCPU::psxMTC0(uint32_t code) { MTC0(_Rd_, _rRt_); }

void InterpretedCPU::psxMFC2(uint32_t code) {
    gteDrainIfStalling();
    gteStall();
    // load delay = 1 latency
    if (!_Rt_) return;
    gteCheckStaleRead("MFC2", false, _Rd_);
    maybeCancelDelayedLoad(_Rt_);
    delayedLoadRef(_Rt_) = PCSX::g_emulator->m_gte->MFC2(code);
}

void InterpretedCPU::psxCFC2(uint32_t code) {
    gteDrainIfStalling();
    gteStall();
    // load delay = 1 latency
    if (!_Rt_) return;
    gteCheckStaleRead("CFC2", true, _Rd_);
    maybeCancelDelayedLoad(_Rt_);
    delayedLoadRef(_Rt_) = PCSX::g_emulator->m_gte->CFC2(code);
}

/*********************************************************
 * Unknown instruction (would generate an exception)     *
 *********************************************************/
void InterpretedCPU::psxNULL(uint32_t code) {
    m_regs.pc.raw() -= 4;
    PCSX::g_system->log(PCSX::LogClass::CPU, _("Encountered reserved opcode from 0x%08x, firing an exception\n"),
                        m_regs.pc);
    exception(Exception::ReservedInstruction, m_inDelaySlot);
}

void InterpretedCPU::psxSPECIAL(uint32_t code) { (*this.*(s_pPsxSPC[_Funct_]))(code); }

void InterpretedCPU::psxREGIMM(uint32_t code) { (*this.*(s_pPsxREG[_Rt_]))(code); }

// BCzF / BCzT. None of the coprocessors drives the condition input, so BCzF
// always branches and BCzT never does. Bit 1 of rt is ignored, and there is
// no branch-likely nullification. With SR.CUz clear, the branch raises a
// coprocessor unusable exception, COP0 included, even in kernel mode.
void InterpretedCPU::psxBCz(uint32_t code, unsigned z) {
    if ((m_regs.CP0.n.Status & (0x10000000 << z)) == 0) {
        m_regs.pc.raw() -= 4;
        exception((static_cast<uint32_t>(Exception::CoprocessorUnusable) << 2) | (z << 28), m_inDelaySlot);
        return;
    }
    markBranch();
    if ((_Rt_ & 1) == 0) doBranch(_BranchTarget_, false);
}

void InterpretedCPU::psxCOP0(uint32_t code) {
    if (_Rs_ == 8) {
        psxBCz(code, 0);
        return;
    }
    // In user mode, MFC0, MTC0 and RFE need SR.CU0.
    if ((_Rs_ == 0 || _Rs_ == 4 || _Rs_ == 16) && (m_regs.CP0.n.Status & 2) && !copUsable(0)) return;
    (*this.*(s_pPsxCP0[_Rs_]))(code);
}

// Raises a coprocessor unusable exception for coprocessor z, and returns false, if SR.CUz is clear.
// There is no COP1 or COP3. With SR.CU1 (CU3) clear, their opcodes, LWCz and SWCz included, raise one even in
// kernel mode, and so do LWC0 and SWC0 with SR.CU0 clear. With the bit set they raise nothing, and are ignored
// here: on silicon, MFCz and CFCz load an unspecified value and SWCz stores one.
bool InterpretedCPU::copUsable(unsigned z) {
    if (m_regs.CP0.n.Status & (0x10000000 << z)) return true;
    m_regs.pc.raw() -= 4;
    exception((static_cast<uint32_t>(Exception::CoprocessorUnusable) << 2) | (z << 28), m_inDelaySlot);
    return false;
}

void InterpretedCPU::psxLSCz(uint32_t code) { copUsable((code >> 26) & 3); }

void InterpretedCPU::psxCOP1(uint32_t code) {  // Accesses to the (nonexistent) FPU
    if (_Rs_ == 8) {
        psxBCz(code, 1);
        return;
    }
    if (!copUsable(1)) return;
    PCSX::g_system->log(PCSX::LogClass::CPU,
                        _("Attempted to use an invalid floating point instruction from 0x%08x. Ignored.\n"),
                        m_regs.pc - 4);
}

void InterpretedCPU::psxCOP2(uint32_t code) {
    if (_Rs_ == 8) {
        psxBCz(code, 2);
        return;
    }
    if (!copUsable(2)) return;

    if ((code & 0x02000000) == 0) {
        (*this.*(s_pPsxCP2[_Funct_]))(code);
        return;
    }
    gteCommand(code);
}

void InterpretedCPU::gteCommand(uint32_t code) {
    gteDrainIfStalling();
    gteStart(gteLatency(_Funct_));
    gteRunCommand(code, [](PCSX::R3000Acpu* cpu, uint32_t code) {
        auto self = static_cast<InterpretedCPU*>(cpu);
        (*self.*(self->s_pPsxCP2[_Funct_]))(code);
    });
}

void InterpretedCPU::psxCOP3(uint32_t code) {
    if (_Rs_ == 8) {
        psxBCz(code, 3);
        return;
    }
    if (!copUsable(3)) return;
    PCSX::g_system->log(PCSX::LogClass::CPU, _("Attempted to access COP3 from 0x%08x. Ignored\n"), m_regs.pc - 4);
}

void InterpretedCPU::gteMove(uint32_t code) { (*this.*(s_pPsxCP2BSC[_Rs_]))(code); }

const InterpretedCPU::intFunc_t InterpretedCPU::s_psxBSC[64] = {
    &InterpretedCPU::psxSPECIAL, &InterpretedCPU::psxREGIMM, &InterpretedCPU::psxJ,    &InterpretedCPU::psxJAL,    // 00
    &InterpretedCPU::psxBEQ,     &InterpretedCPU::psxBNE,    &InterpretedCPU::psxBLEZ, &InterpretedCPU::psxBGTZ,   // 04
    &InterpretedCPU::psxADDI,    &InterpretedCPU::psxADDIU,  &InterpretedCPU::psxSLTI, &InterpretedCPU::psxSLTIU,  // 08
    &InterpretedCPU::psxANDI,    &InterpretedCPU::psxORI,    &InterpretedCPU::psxXORI, &InterpretedCPU::psxLUI,    // 0c
    &InterpretedCPU::psxCOP0,    &InterpretedCPU::psxCOP1,   &InterpretedCPU::psxCOP2, &InterpretedCPU::psxCOP3,   // 10
    &InterpretedCPU::psxNULL,    &InterpretedCPU::psxNULL,   &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,   // 14
    &InterpretedCPU::psxNULL,    &InterpretedCPU::psxNULL,   &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,   // 18
    &InterpretedCPU::psxNULL,    &InterpretedCPU::psxNULL,   &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,   // 1c
    &InterpretedCPU::psxLB,      &InterpretedCPU::psxLH,     &InterpretedCPU::psxLWL,  &InterpretedCPU::psxLW,     // 20
    &InterpretedCPU::psxLBU,     &InterpretedCPU::psxLHU,    &InterpretedCPU::psxLWR,  &InterpretedCPU::psxNULL,   // 24
    &InterpretedCPU::psxSB,      &InterpretedCPU::psxSH,     &InterpretedCPU::psxSWL,  &InterpretedCPU::psxSW,     // 28
    &InterpretedCPU::psxNULL,    &InterpretedCPU::psxNULL,   &InterpretedCPU::psxSWR,  &InterpretedCPU::psxNULL,   // 2c
    &InterpretedCPU::psxLSCz,    &InterpretedCPU::psxLSCz,   &InterpretedCPU::gteLWC2, &InterpretedCPU::psxLSCz,   // 30
    &InterpretedCPU::psxNULL,    &InterpretedCPU::psxNULL,   &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,   // 34
    &InterpretedCPU::psxLSCz,    &InterpretedCPU::psxLSCz,   &InterpretedCPU::gteSWC2, &InterpretedCPU::psxLSCz,   // 38
    &InterpretedCPU::psxNULL,    &InterpretedCPU::psxNULL,   &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,   // 3c
};

const InterpretedCPU::intFunc_t InterpretedCPU::s_psxSPC[64] = {
    &InterpretedCPU::psxSLL,     &InterpretedCPU::psxNULL,  &InterpretedCPU::psxSRL,  &InterpretedCPU::psxSRA,   // 00
    &InterpretedCPU::psxSLLV,    &InterpretedCPU::psxNULL,  &InterpretedCPU::psxSRLV, &InterpretedCPU::psxSRAV,  // 04
    &InterpretedCPU::psxJR,      &InterpretedCPU::psxJALR,  &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 08
    &InterpretedCPU::psxSYSCALL, &InterpretedCPU::psxBREAK, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 0c
    &InterpretedCPU::psxMFHI,    &InterpretedCPU::psxMTHI,  &InterpretedCPU::psxMFLO, &InterpretedCPU::psxMTLO,  // 10
    &InterpretedCPU::psxNULL,    &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 14
    &InterpretedCPU::psxMULT,    &InterpretedCPU::psxMULTU, &InterpretedCPU::psxDIV,  &InterpretedCPU::psxDIVU,  // 18
    &InterpretedCPU::psxNULL,    &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 1c
    &InterpretedCPU::psxADD,     &InterpretedCPU::psxADDU,  &InterpretedCPU::psxSUB,  &InterpretedCPU::psxSUBU,  // 20
    &InterpretedCPU::psxAND,     &InterpretedCPU::psxOR,    &InterpretedCPU::psxXOR,  &InterpretedCPU::psxNOR,   // 24
    &InterpretedCPU::psxNULL,    &InterpretedCPU::psxNULL,  &InterpretedCPU::psxSLT,  &InterpretedCPU::psxSLTU,  // 28
    &InterpretedCPU::psxNULL,    &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 2c
    &InterpretedCPU::psxNULL,    &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 30
    &InterpretedCPU::psxNULL,    &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 34
    &InterpretedCPU::psxNULL,    &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 38
    &InterpretedCPU::psxNULL,    &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 3c
};

// The REGIMM instruction is actually valid for every single value that the rt field might have
// If the lowest bit of the rt field is 1 then the instruction is a BGEZ, otherwise it's a BLTZ.
// If ((_Rt_ >> 4) & 0xF) == 0x8 then the instruction should link the return address to $ra, otherwise not.
const InterpretedCPU::intFunc_t InterpretedCPU::s_psxREG[32] = {
    &InterpretedCPU::psxBLTZ,   &InterpretedCPU::psxBGEZ,   &InterpretedCPU::psxBLTZ, &InterpretedCPU::psxBGEZ,  // 00
    &InterpretedCPU::psxBLTZ,   &InterpretedCPU::psxBGEZ,   &InterpretedCPU::psxBLTZ, &InterpretedCPU::psxBGEZ,  // 04
    &InterpretedCPU::psxBLTZ,   &InterpretedCPU::psxBGEZ,   &InterpretedCPU::psxBLTZ, &InterpretedCPU::psxBGEZ,  // 08
    &InterpretedCPU::psxBLTZ,   &InterpretedCPU::psxBGEZ,   &InterpretedCPU::psxBLTZ, &InterpretedCPU::psxBGEZ,  // 0c
    &InterpretedCPU::psxBLTZAL, &InterpretedCPU::psxBGEZAL, &InterpretedCPU::psxBLTZ, &InterpretedCPU::psxBGEZ,  // 10
    &InterpretedCPU::psxBLTZ,   &InterpretedCPU::psxBGEZ,   &InterpretedCPU::psxBLTZ, &InterpretedCPU::psxBGEZ,  // 14
    &InterpretedCPU::psxBLTZ,   &InterpretedCPU::psxBGEZ,   &InterpretedCPU::psxBLTZ, &InterpretedCPU::psxBGEZ,  // 18
    &InterpretedCPU::psxBLTZ,   &InterpretedCPU::psxBGEZ,   &InterpretedCPU::psxBLTZ, &InterpretedCPU::psxBGEZ   // 1c
};

const InterpretedCPU::intFunc_t InterpretedCPU::s_psxCP0[32] = {
    &InterpretedCPU::psxMFC0, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 00
    &InterpretedCPU::psxMTC0, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 04
    &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 08
    &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 0c
    &InterpretedCPU::psxRFE,  &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 10
    &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 14
    &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 18
    &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 1c
};

const InterpretedCPU::intFunc_t InterpretedCPU::s_psxCP2[64] = {
    &InterpretedCPU::gteMove, &InterpretedCPU::gteRTPS,  &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL,  // 00
    &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  &InterpretedCPU::gteNCLIP, &InterpretedCPU::psxNULL,  // 04
    &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL,  // 08
    &InterpretedCPU::gteOP,   &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL,  // 0c
    &InterpretedCPU::gteDPCS, &InterpretedCPU::gteINTPL, &InterpretedCPU::gteMVMVA, &InterpretedCPU::gteNCDS,  // 10
    &InterpretedCPU::gteCDP,  &InterpretedCPU::psxNULL,  &InterpretedCPU::gteNCDT,  &InterpretedCPU::psxNULL,  // 14
    &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL,  &InterpretedCPU::gteNCCS,  // 18
    &InterpretedCPU::gteCC,   &InterpretedCPU::psxNULL,  &InterpretedCPU::gteNCS,   &InterpretedCPU::psxNULL,  // 1c
    &InterpretedCPU::gteNCT,  &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL,  // 20
    &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL,  // 24
    &InterpretedCPU::gteSQR,  &InterpretedCPU::gteDCPL,  &InterpretedCPU::gteDPCT,  &InterpretedCPU::psxNULL,  // 28
    &InterpretedCPU::psxNULL, &InterpretedCPU::gteAVSZ3, &InterpretedCPU::gteAVSZ4, &InterpretedCPU::psxNULL,  // 2c
    &InterpretedCPU::gteRTPT, &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL,  // 30
    &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL,  // 34
    &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL,  &InterpretedCPU::psxNULL,  // 38
    &InterpretedCPU::psxNULL, &InterpretedCPU::gteGPF,   &InterpretedCPU::gteGPL,   &InterpretedCPU::gteNCCT,  // 3c
};

const InterpretedCPU::intFunc_t InterpretedCPU::s_psxCP2BSC[32] = {
    &InterpretedCPU::psxMFC2, &InterpretedCPU::psxNULL, &InterpretedCPU::psxCFC2, &InterpretedCPU::psxNULL,  // 00
    &InterpretedCPU::gteMTC2, &InterpretedCPU::psxNULL, &InterpretedCPU::gteCTC2, &InterpretedCPU::psxNULL,  // 04
    &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 08
    &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 0c
    &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 10
    &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 14
    &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 18
    &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL, &InterpretedCPU::psxNULL,  // 1c
};

/////////////////////////////////////////////
// PGXP wrapper functions
/////////////////////////////////////////////

void InterpretedCPU::pgxpPsxNULL(uint32_t code) {}

#define psxMTC2 gteMTC2
#define psxCTC2 gteCTC2
#define psxLWC2 gteLWC2
#define psxSWC2 gteSWC2

// Choose between debug and direct function
#ifdef PGXP_CPU_DEBUG
#define PGXP_PSX_FUNC_OP(pu, op, nReg) PGXP_psxTraceOp##nReg
#define PGXP_DBG_OP_E(op) DBG_E_##op,
#else
#define PGXP_PSX_FUNC_OP(pu, op, nReg) PGXP_##pu##_##op
#define PGXP_DBG_OP_E(op)
#endif

#define PGXP_INT_FUNC(pu, op)                               \
    void InterpretedCPU::pgxpPsx##op(uint32_t code) {       \
        PGXP_PSX_FUNC_OP(pu, op, )(PGXP_DBG_OP_E(op) code); \
        psx##op(code);                                      \
    }

#define PGXP_INT_FUNC_0_1(pu, op, test, nReg, reg1)                        \
    void InterpretedCPU::pgxpPsx##op(uint32_t code) {                      \
        if (test) {                                                        \
            psx##op(code);                                                 \
            return;                                                        \
        }                                                                  \
        uint32_t tempInstr = code;                                         \
        psx##op(code);                                                     \
        PGXP_PSX_FUNC_OP(pu, op, nReg)(PGXP_DBG_OP_E(op) tempInstr, reg1); \
    }

#define PGXP_INT_FUNC_1_0(pu, op, test, nReg, reg1)                   \
    void InterpretedCPU::pgxpPsx##op(uint32_t code) {                 \
        if (test) {                                                   \
            psx##op(code);                                            \
            return;                                                   \
        }                                                             \
        PGXP_PSX_FUNC_OP(pu, op, nReg)(PGXP_DBG_OP_E(op) code, reg1); \
        psx##op(code);                                                \
    }

#define PGXP_INT_FUNC_1_1(pu, op, test, nReg, reg1, reg2)                         \
    void InterpretedCPU::pgxpPsx##op(uint32_t code) {                             \
        if (test) {                                                               \
            psx##op(code);                                                        \
            return;                                                               \
        }                                                                         \
        uint32_t tempInstr = code;                                                \
        uint32_t temp2 = reg2;                                                    \
        const uint32_t pcBefore = m_regs.pc.raw();                                \
        psx##op(code);                                                            \
        if (m_regs.pc.raw() != pcBefore) return;                                  \
        PGXP_PSX_FUNC_OP(pu, op, nReg)(PGXP_DBG_OP_E(op) tempInstr, reg1, temp2); \
    }

#define PGXP_INT_FUNC_0_2(pu, op, test, nReg, reg1, reg2)                        \
    void InterpretedCPU::pgxpPsx##op(uint32_t code) {                            \
        if (test) {                                                              \
            psx##op(code);                                                       \
            return;                                                              \
        }                                                                        \
        uint32_t tempInstr = code;                                               \
        psx##op(code);                                                           \
        PGXP_PSX_FUNC_OP(pu, op, nReg)(PGXP_DBG_OP_E(op) tempInstr, reg1, reg2); \
    }

#define PGXP_INT_FUNC_2_0(pu, op, test, nReg, reg1, reg2)                          \
    void InterpretedCPU::pgxpPsx##op(uint32_t code) {                              \
        if (test) {                                                                \
            psx##op(code);                                                         \
            return;                                                                \
        }                                                                          \
        uint32_t tempInstr = code;                                                 \
        uint32_t temp1 = reg1;                                                     \
        uint32_t temp2 = reg2;                                                     \
        psx##op(code);                                                             \
        PGXP_PSX_FUNC_OP(pu, op, nReg)(PGXP_DBG_OP_E(op) tempInstr, temp1, temp2); \
    }

#define PGXP_INT_FUNC_2_1(pu, op, test, nReg, reg1, reg2, reg3)                          \
    void InterpretedCPU::pgxpPsx##op(uint32_t code) {                                    \
        if (test) {                                                                      \
            psx##op(code);                                                               \
            return;                                                                      \
        }                                                                                \
        uint32_t tempInstr = code;                                                       \
        uint32_t temp2 = reg2;                                                           \
        uint32_t temp3 = reg3;                                                           \
        const uint32_t pcBefore = m_regs.pc.raw();                                       \
        psx##op(code);                                                                   \
        if (m_regs.pc.raw() != pcBefore) return;                                         \
        PGXP_PSX_FUNC_OP(pu, op, nReg)(PGXP_DBG_OP_E(op) tempInstr, reg1, temp2, temp3); \
    }

#define PGXP_INT_FUNC_2_2(pu, op, test, nReg, reg1, reg2, reg3, reg4)                          \
    void InterpretedCPU::pgxpPsx##op(uint32_t code) {                                          \
        if (test) {                                                                            \
            psx##op(code);                                                                     \
            return;                                                                            \
        }                                                                                      \
        uint32_t tempInstr = code;                                                             \
        uint32_t temp3 = reg3;                                                                 \
        uint32_t temp4 = reg4;                                                                 \
        psx##op(code);                                                                         \
        PGXP_PSX_FUNC_OP(pu, op, nReg)(PGXP_DBG_OP_E(op) tempInstr, reg1, reg2, temp3, temp4); \
    }

// Rt = Rs op imm
PGXP_INT_FUNC_1_1(CPU, ADDI, !_Rt_, 2, m_regs.GPR.r[_Rt_], m_regs.GPR.r[_Rs_])
PGXP_INT_FUNC_1_1(CPU, ADDIU, !_Rt_, 2, m_regs.GPR.r[_Rt_], m_regs.GPR.r[_Rs_])
PGXP_INT_FUNC_1_1(CPU, ANDI, !_Rt_, 2, m_regs.GPR.r[_Rt_], m_regs.GPR.r[_Rs_])
PGXP_INT_FUNC_1_1(CPU, ORI, !_Rt_, 2, m_regs.GPR.r[_Rt_], m_regs.GPR.r[_Rs_])
PGXP_INT_FUNC_1_1(CPU, XORI, !_Rt_, 2, m_regs.GPR.r[_Rt_], m_regs.GPR.r[_Rs_])
PGXP_INT_FUNC_1_1(CPU, SLTI, !_Rt_, 2, m_regs.GPR.r[_Rt_], m_regs.GPR.r[_Rs_])
PGXP_INT_FUNC_1_1(CPU, SLTIU, !_Rt_, 2, m_regs.GPR.r[_Rt_], m_regs.GPR.r[_Rs_])

// Rt = imm
PGXP_INT_FUNC_0_1(CPU, LUI, !_Rt_, 1, m_regs.GPR.r[_Rt_])

// Rd = Rs op Rt
PGXP_INT_FUNC_2_1(CPU, ADD, !_Rd_, 3, m_regs.GPR.r[_Rd_], m_regs.GPR.r[_Rs_], m_regs.GPR.r[_Rt_])
PGXP_INT_FUNC_2_1(CPU, ADDU, !_Rd_, 3, m_regs.GPR.r[_Rd_], m_regs.GPR.r[_Rs_], m_regs.GPR.r[_Rt_])
PGXP_INT_FUNC_2_1(CPU, SUB, !_Rd_, 3, m_regs.GPR.r[_Rd_], m_regs.GPR.r[_Rs_], m_regs.GPR.r[_Rt_])
PGXP_INT_FUNC_2_1(CPU, SUBU, !_Rd_, 3, m_regs.GPR.r[_Rd_], m_regs.GPR.r[_Rs_], m_regs.GPR.r[_Rt_])
PGXP_INT_FUNC_2_1(CPU, AND, !_Rd_, 3, m_regs.GPR.r[_Rd_], m_regs.GPR.r[_Rs_], m_regs.GPR.r[_Rt_])
PGXP_INT_FUNC_2_1(CPU, OR, !_Rd_, 3, m_regs.GPR.r[_Rd_], m_regs.GPR.r[_Rs_], m_regs.GPR.r[_Rt_])
PGXP_INT_FUNC_2_1(CPU, XOR, !_Rd_, 3, m_regs.GPR.r[_Rd_], m_regs.GPR.r[_Rs_], m_regs.GPR.r[_Rt_])
PGXP_INT_FUNC_2_1(CPU, NOR, !_Rd_, 3, m_regs.GPR.r[_Rd_], m_regs.GPR.r[_Rs_], m_regs.GPR.r[_Rt_])
PGXP_INT_FUNC_2_1(CPU, SLT, !_Rd_, 3, m_regs.GPR.r[_Rd_], m_regs.GPR.r[_Rs_], m_regs.GPR.r[_Rt_])
PGXP_INT_FUNC_2_1(CPU, SLTU, !_Rd_, 3, m_regs.GPR.r[_Rd_], m_regs.GPR.r[_Rs_], m_regs.GPR.r[_Rt_])

// Hi/Lo = Rs op Rt
PGXP_INT_FUNC_2_2(CPU, MULT, 0, 4, m_regs.GPR.n.hi, m_regs.GPR.n.lo, m_regs.GPR.r[_Rs_], m_regs.GPR.r[_Rt_])
PGXP_INT_FUNC_2_2(CPU, MULTU, 0, 4, m_regs.GPR.n.hi, m_regs.GPR.n.lo, m_regs.GPR.r[_Rs_], m_regs.GPR.r[_Rt_])
PGXP_INT_FUNC_2_2(CPU, DIV, 0, 4, m_regs.GPR.n.hi, m_regs.GPR.n.lo, m_regs.GPR.r[_Rs_], m_regs.GPR.r[_Rt_])
PGXP_INT_FUNC_2_2(CPU, DIVU, 0, 4, m_regs.GPR.n.hi, m_regs.GPR.n.lo, m_regs.GPR.r[_Rs_], m_regs.GPR.r[_Rt_])

// Mem[addr] = Rt
PGXP_INT_FUNC_1_1(CPU, SB, 0, 2, m_regs.GPR.r[_Rt_], _oB_)
PGXP_INT_FUNC_1_1(CPU, SH, 0, 2, m_regs.GPR.r[_Rt_], _oB_)
PGXP_INT_FUNC_1_1(CPU, SW, 0, 2, m_regs.GPR.r[_Rt_], _oB_)
PGXP_INT_FUNC_1_1(CPU, SWL, 0, 2, m_regs.GPR.r[_Rt_], _oB_)
PGXP_INT_FUNC_1_1(CPU, SWR, 0, 2, m_regs.GPR.r[_Rt_], _oB_)

// Rt = Mem[addr]
PGXP_INT_FUNC_1_1(CPU, LWL, 0, 2, m_regs.GPR.r[_Rt_], _oB_)
PGXP_INT_FUNC_1_1(CPU, LW, 0, 2, m_regs.GPR.r[_Rt_], _oB_)
PGXP_INT_FUNC_1_1(CPU, LWR, 0, 2, m_regs.GPR.r[_Rt_], _oB_)
PGXP_INT_FUNC_1_1(CPU, LH, 0, 2, m_regs.GPR.r[_Rt_], _oB_)
PGXP_INT_FUNC_1_1(CPU, LHU, 0, 2, m_regs.GPR.r[_Rt_], _oB_)
PGXP_INT_FUNC_1_1(CPU, LB, 0, 2, m_regs.GPR.r[_Rt_], _oB_)
PGXP_INT_FUNC_1_1(CPU, LBU, 0, 2, m_regs.GPR.r[_Rt_], _oB_)

// Rd = Rt op Sa
PGXP_INT_FUNC_1_1(CPU, SLL, !_Rd_, 2, m_regs.GPR.r[_Rd_], m_regs.GPR.r[_Rt_])
PGXP_INT_FUNC_1_1(CPU, SRL, !_Rd_, 2, m_regs.GPR.r[_Rd_], m_regs.GPR.r[_Rt_])
PGXP_INT_FUNC_1_1(CPU, SRA, !_Rd_, 2, m_regs.GPR.r[_Rd_], m_regs.GPR.r[_Rt_])

// Rd = Rt op Rs
PGXP_INT_FUNC_2_1(CPU, SLLV, !_Rd_, 3, m_regs.GPR.r[_Rd_], m_regs.GPR.r[_Rt_], m_regs.GPR.r[_Rs_])
PGXP_INT_FUNC_2_1(CPU, SRLV, !_Rd_, 3, m_regs.GPR.r[_Rd_], m_regs.GPR.r[_Rt_], m_regs.GPR.r[_Rs_])
PGXP_INT_FUNC_2_1(CPU, SRAV, !_Rd_, 3, m_regs.GPR.r[_Rd_], m_regs.GPR.r[_Rt_], m_regs.GPR.r[_Rs_])

PGXP_INT_FUNC_1_1(CPU, MFHI, !_Rd_, 2, m_regs.GPR.r[_Rd_], m_regs.GPR.n.hi)
PGXP_INT_FUNC_1_1(CPU, MTHI, 0, 2, m_regs.GPR.n.hi, m_regs.GPR.r[_Rd_])
PGXP_INT_FUNC_1_1(CPU, MFLO, !_Rd_, 2, m_regs.GPR.r[_Rd_], m_regs.GPR.n.lo)
PGXP_INT_FUNC_1_1(CPU, MTLO, 0, 2, m_regs.GPR.n.lo, m_regs.GPR.r[_Rd_])

// COP2 (GTE)
PGXP_INT_FUNC_1_1(GTE, MFC2, !_Rt_, 2, m_regs.GPR.r[_Rt_], m_regs.CP2D.r[_Rd_])
PGXP_INT_FUNC_1_1(GTE, CFC2, !_Rt_, 2, m_regs.GPR.r[_Rt_], m_regs.CP2C.r[_Rd_])
PGXP_INT_FUNC_1_1(GTE, MTC2, 0, 2, m_regs.CP2D.r[_Rd_], m_regs.GPR.r[_Rt_])
PGXP_INT_FUNC_1_1(GTE, CTC2, 0, 2, m_regs.CP2C.r[_Rd_], m_regs.GPR.r[_Rt_])

PGXP_INT_FUNC_1_1(GTE, LWC2, 0, 2, m_regs.CP2D.r[_Rt_], _oB_)
PGXP_INT_FUNC_1_1(GTE, SWC2, 0, 2, m_regs.CP2D.r[_Rt_], _oB_)

// COP0
PGXP_INT_FUNC_1_1(CP0, MFC0, !_Rd_, 2, m_regs.GPR.r[_Rt_], m_regs.CP0.r[_Rd_])
PGXP_INT_FUNC_1_1(CP0, MTC0, !_Rt_, 2, m_regs.CP0.r[_Rd_], m_regs.GPR.r[_Rt_])
PGXP_INT_FUNC(CP0, RFE)

// end of PGXP

// Trace all functions using PGXP
const InterpretedCPU::intFunc_t InterpretedCPU::s_pgxpPsxBSC[64] = {
    &InterpretedCPU::psxSPECIAL,  &InterpretedCPU::psxREGIMM,     // 00
    &InterpretedCPU::psxJ,        &InterpretedCPU::psxJAL,        // 02
    &InterpretedCPU::psxBEQ,      &InterpretedCPU::psxBNE,        // 04
    &InterpretedCPU::psxBLEZ,     &InterpretedCPU::psxBGTZ,       // 06
    &InterpretedCPU::pgxpPsxADDI, &InterpretedCPU::pgxpPsxADDIU,  // 08
    &InterpretedCPU::pgxpPsxSLTI, &InterpretedCPU::pgxpPsxSLTIU,  // 0a
    &InterpretedCPU::pgxpPsxANDI, &InterpretedCPU::pgxpPsxORI,    // 0c
    &InterpretedCPU::pgxpPsxXORI, &InterpretedCPU::pgxpPsxLUI,    // 0e
    &InterpretedCPU::psxCOP0,     &InterpretedCPU::psxCOP1,       // 10
    &InterpretedCPU::psxCOP2,     &InterpretedCPU::psxCOP3,       // 12
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,       // 14
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,       // 16
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,       // 18
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,       // 1a
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,       // 1c
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,       // 1e
    &InterpretedCPU::pgxpPsxLB,   &InterpretedCPU::pgxpPsxLH,     // 20
    &InterpretedCPU::pgxpPsxLWL,  &InterpretedCPU::pgxpPsxLW,     // 22
    &InterpretedCPU::pgxpPsxLBU,  &InterpretedCPU::pgxpPsxLHU,    // 24
    &InterpretedCPU::pgxpPsxLWR,  &InterpretedCPU::pgxpPsxNULL,   // 26
    &InterpretedCPU::pgxpPsxSB,   &InterpretedCPU::pgxpPsxSH,     // 28
    &InterpretedCPU::pgxpPsxSWL,  &InterpretedCPU::pgxpPsxSW,     // 2a
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,   // 2c
    &InterpretedCPU::pgxpPsxSWR,  &InterpretedCPU::pgxpPsxNULL,   // 2e
    &InterpretedCPU::psxLSCz,     &InterpretedCPU::psxLSCz,       // 30
    &InterpretedCPU::pgxpPsxLWC2, &InterpretedCPU::psxLSCz,       // 32
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,       // 34
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,       // 36
    &InterpretedCPU::psxLSCz,     &InterpretedCPU::psxLSCz,       // 38
    &InterpretedCPU::pgxpPsxSWC2, &InterpretedCPU::psxLSCz,       // 3a
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,       // 3c
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,       // 3e
};

const InterpretedCPU::intFunc_t InterpretedCPU::s_pgxpPsxSPC[64] = {
    &InterpretedCPU::pgxpPsxSLL,  &InterpretedCPU::pgxpPsxNULL,   // 00
    &InterpretedCPU::pgxpPsxSRL,  &InterpretedCPU::pgxpPsxSRA,    // 02
    &InterpretedCPU::pgxpPsxSLLV, &InterpretedCPU::pgxpPsxNULL,   // 04
    &InterpretedCPU::pgxpPsxSRLV, &InterpretedCPU::pgxpPsxSRAV,   // 06
    &InterpretedCPU::psxJR,       &InterpretedCPU::psxJALR,       // 08
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,       // 0a
    &InterpretedCPU::psxSYSCALL,  &InterpretedCPU::psxBREAK,      // 0c
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,       // 0e
    &InterpretedCPU::pgxpPsxMFHI, &InterpretedCPU::pgxpPsxMTHI,   // 10
    &InterpretedCPU::pgxpPsxMFLO, &InterpretedCPU::pgxpPsxMTLO,   // 12
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,   // 14
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,   // 16
    &InterpretedCPU::pgxpPsxMULT, &InterpretedCPU::pgxpPsxMULTU,  // 18
    &InterpretedCPU::pgxpPsxDIV,  &InterpretedCPU::pgxpPsxDIVU,   // 1a
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,   // 1c
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,   // 1e
    &InterpretedCPU::pgxpPsxADD,  &InterpretedCPU::pgxpPsxADDU,   // 20
    &InterpretedCPU::pgxpPsxSUB,  &InterpretedCPU::pgxpPsxSUBU,   // 22
    &InterpretedCPU::pgxpPsxAND,  &InterpretedCPU::pgxpPsxOR,     // 24
    &InterpretedCPU::pgxpPsxXOR,  &InterpretedCPU::pgxpPsxNOR,    // 26
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,   // 28
    &InterpretedCPU::pgxpPsxSLT,  &InterpretedCPU::pgxpPsxSLTU,   // 2a
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,   // 2c
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,   // 2e
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,   // 30
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,   // 32
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,   // 34
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,   // 36
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,   // 38
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,   // 3a
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,   // 3c
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,   // 3e
};

const InterpretedCPU::intFunc_t InterpretedCPU::s_pgxpPsxCP0[32] = {
    &InterpretedCPU::pgxpPsxMFC0, &InterpretedCPU::pgxpPsxNULL,  // 00
    &InterpretedCPU::psxNULL,     &InterpretedCPU::pgxpPsxNULL,  // 02
    &InterpretedCPU::pgxpPsxMTC0, &InterpretedCPU::pgxpPsxNULL,  // 04
    &InterpretedCPU::psxNULL,     &InterpretedCPU::pgxpPsxNULL,  // 06
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 08
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 0a
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 0c
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 0e
    &InterpretedCPU::pgxpPsxRFE,  &InterpretedCPU::pgxpPsxNULL,  // 10
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 12
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 14
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 16
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 18
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 1a
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 1c
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 1e
};

const InterpretedCPU::intFunc_t InterpretedCPU::s_pgxpPsxCP2BSC[32] = {
    &InterpretedCPU::pgxpPsxMFC2, &InterpretedCPU::pgxpPsxNULL,  // 00
    &InterpretedCPU::pgxpPsxCFC2, &InterpretedCPU::pgxpPsxNULL,  // 02
    &InterpretedCPU::pgxpPsxMTC2, &InterpretedCPU::pgxpPsxNULL,  // 04
    &InterpretedCPU::pgxpPsxCTC2, &InterpretedCPU::pgxpPsxNULL,  // 06
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 08
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 0a
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 0c
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 0e
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 10
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 12
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 14
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 16
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 18
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 1a
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 1c
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 1e
};

// Trace memory functions only
const InterpretedCPU::intFunc_t InterpretedCPU::s_pgxpPsxBSCMem[64] = {
    &InterpretedCPU::psxSPECIAL,  &InterpretedCPU::psxREGIMM,    // 00
    &InterpretedCPU::psxJ,        &InterpretedCPU::psxJAL,       // 02
    &InterpretedCPU::psxBEQ,      &InterpretedCPU::psxBNE,       // 04
    &InterpretedCPU::psxBLEZ,     &InterpretedCPU::psxBGTZ,      // 06
    &InterpretedCPU::psxADDI,     &InterpretedCPU::psxADDIU,     // 08
    &InterpretedCPU::psxSLTI,     &InterpretedCPU::psxSLTIU,     // 0a
    &InterpretedCPU::psxANDI,     &InterpretedCPU::psxORI,       // 0c
    &InterpretedCPU::psxXORI,     &InterpretedCPU::psxLUI,       // 0e
    &InterpretedCPU::psxCOP0,     &InterpretedCPU::psxCOP1,      // 10
    &InterpretedCPU::psxCOP2,     &InterpretedCPU::psxCOP3,      // 12
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,      // 14
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,      // 16
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,      // 18
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,      // 1a
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,      // 1c
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,      // 1e
    &InterpretedCPU::pgxpPsxLB,   &InterpretedCPU::pgxpPsxLH,    // 20
    &InterpretedCPU::pgxpPsxLWL,  &InterpretedCPU::pgxpPsxLW,    // 22
    &InterpretedCPU::pgxpPsxLBU,  &InterpretedCPU::pgxpPsxLHU,   // 24
    &InterpretedCPU::pgxpPsxLWR,  &InterpretedCPU::pgxpPsxNULL,  // 26
    &InterpretedCPU::pgxpPsxSB,   &InterpretedCPU::pgxpPsxSH,    // 28
    &InterpretedCPU::pgxpPsxSWL,  &InterpretedCPU::pgxpPsxSW,    // 2a
    &InterpretedCPU::pgxpPsxNULL, &InterpretedCPU::pgxpPsxNULL,  // 2c
    &InterpretedCPU::pgxpPsxSWR,  &InterpretedCPU::pgxpPsxNULL,  // 2e
    &InterpretedCPU::psxLSCz,     &InterpretedCPU::psxLSCz,      // 30
    &InterpretedCPU::pgxpPsxLWC2, &InterpretedCPU::psxLSCz,      // 32
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,      // 34
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,      // 36
    &InterpretedCPU::psxLSCz,     &InterpretedCPU::psxLSCz,      // 38
    &InterpretedCPU::pgxpPsxSWC2, &InterpretedCPU::psxLSCz,      // 3a
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,      // 3c
    &InterpretedCPU::psxNULL,     &InterpretedCPU::psxNULL,      // 3e
};

///////////////////////////////////////////

bool InterpretedCPU::Init() { return true; }
void InterpretedCPU::Reset() {
    R3000Acpu::Reset();
    m_nextIsDelaySlot = false;
    m_inDelaySlot = false;
    m_nextIsBranchSlot = false;
    m_inBranchSlot = false;
    m_pendingSWInt = false;
    m_delayedLoadInfo[0].active = false;
    m_delayedLoadInfo[1].active = false;
    m_delayedLoadInfo[0].pcActive = false;
    m_delayedLoadInfo[1].pcActive = false;
}
void InterpretedCPU::Execute() {
    ZoneScoped;
#ifdef DYNAREC_WASM
    PCSX::WasmJit::recordState(m_regs);
#endif
    while (hasToRun()) runBlock();
}

void InterpretedCPU::runBlock() {
    const bool& debug = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                            .get<PCSX::Emulator::DebugSettings::Debug>();
    const bool& trace = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                            .get<PCSX::Emulator::DebugSettings::Trace>();
    const bool& skipISR = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                              .get<PCSX::Emulator::DebugSettings::SkipISR>();
    // The cop0 debug unit is always live on silicon: a guest that arms DCIC gets the debug
    // path whether or not the debugger is enabled.
    if (debug || cop0Armed()) {
        if (!trace || (skipISR && m_inISR)) {
            execBlock<true, false>();
        } else {
            execBlock<true, true>();
        }
    } else {
        if (!trace || (skipISR && m_inISR)) {
            execBlock<false, false>();
        } else {
            execBlock<false, true>();
        }
    }
}

PCSX::R3000Acpu::RunUntilResult InterpretedCPU::RunUntil(uint32_t stopPC, uint64_t cycleBudget) {
    ZoneScoped;
    /* Nesting would re-enter execBlock on top of a live one and shred the delayed-load
       ping-pong underneath it. The dangerous callers are Lua handlers run from inside an
       instruction: a PCSX.execSlots function or a Lua read handler. Breakpoints can't get
       here, since the execBlock below has debug off. An ExecutionFlow event listener is
       fine, since those fire from hasToRun() between blocks, which is the same point
       UI::shellReached does its own wholesale register surgery from. */
    if (m_inRunUntil || m_inInstruction) return RunUntilResult::Reentered;
    m_inRunUntil = true;
    /* Even at a clean boundary a branch may have left a delay slot pending, and the callee
       must not inherit it. Park the bookkeeping and hand it back untouched. */
    const bool savedNextIsDelaySlot = m_nextIsDelaySlot;
    const bool savedInDelaySlot = m_inDelaySlot;
    const bool savedNextIsBranchSlot = m_nextIsBranchSlot;
    const uint32_t savedNextSlotBranchPC = m_nextSlotBranchPC;
    const unsigned savedCurrentDelayedLoad = m_currentDelayedLoad;
    const auto savedDelayedLoad0 = m_delayedLoadInfo[0];
    const auto savedDelayedLoad1 = m_delayedLoadInfo[1];
    m_nextIsDelaySlot = false;
    m_inDelaySlot = false;
    m_nextIsBranchSlot = false;
    m_delayedLoadInfo[0].active = false;
    m_delayedLoadInfo[1].active = false;
    m_delayedLoadInfo[0].pcActive = false;
    m_delayedLoadInfo[1].pcActive = false;

    /* exception() honours the first-chance mask by printing a line and calling
       g_system->pause(true), which stops the WHOLE emulator - including a -run that some
       other part of the harness is relying on. A call that faults is a result here, not an
       incident: we report the code, EPC and BadVAddr in the return value and leave the
       machine alone. Park the mask for the duration. */
    auto& debugSettings = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>();
    const uint32_t savedFirstChance = debugSettings.get<PCSX::Emulator::DebugSettings::FirstChanceException>();
    debugSettings.get<PCSX::Emulator::DebugSettings::FirstChanceException>() = 0;

    const uint64_t deadline = m_regs.cycle + cycleBudget;
    /* m_inISR is how we hear about an exception: exception() sets it unconditionally, and
       it covers the cop0 vectors too, which enumerating the four vector addresses wouldn't.
       We own it for the duration and hand it back the way we found it. */
    const bool wasInISR = m_inISR;
    m_inISR = false;
    /* Handed back on every way out, including an exception thrown by a Lua memory callback
       from inside execBlock, or the next call would see m_inRunUntil still set. */
    struct HandBack {
        std::function<void()> f;
        ~HandBack() { f(); }
    } handBack{[&]() {
        debugSettings.get<PCSX::Emulator::DebugSettings::FirstChanceException>() = savedFirstChance;
        m_inISR = wasInISR;
        m_nextIsDelaySlot = savedNextIsDelaySlot;
        m_inDelaySlot = savedInDelaySlot;
        m_nextIsBranchSlot = savedNextIsBranchSlot;
        m_nextSlotBranchPC = savedNextSlotBranchPC;
        m_currentDelayedLoad = savedCurrentDelayedLoad;
        m_delayedLoadInfo[0] = savedDelayedLoad0;
        m_delayedLoadInfo[1] = savedDelayedLoad1;
        m_inRunUntil = false;
    }};
    auto result = RunUntilResult::OutOfCycles;
    while (true) {
        if (m_regs.pc == stopPC) {
            /* A load in the return jump's delay slot is still in flight here; retire it, or
               the caller reads the register before it lands and the hand back drops it. */
            m_currentDelayedLoad ^= 1;
            flushCurrentDelayedLoad();
            result = RunUntilResult::Reached;
            break;
        }
        if (m_regs.cycle >= deadline) break;
        execBlock<false, false, true>();
        if (m_inISR) {
            result = RunUntilResult::Exception;
            break;
        }
    }
    return result;
}

PCSX::R3000Acpu::RunSliceResult InterpretedCPU::RunSlice(uint64_t cycleBudget, bool sandbox, uint64_t& spent,
                                                         uint64_t& violations, bool& clean) {
    ZoneScoped;
    clean = true;
    /* Same hazard as RunUntil: a nested run would re-enter execBlock on top of a live one. The
       flag is shared, so each of the two refuses to start inside the other, and both refuse to
       start from inside an instruction, whatever is running it. */
    if (m_inRunUntil || m_inInstruction) return RunSliceResult::Reentered;
    m_inRunUntil = true;
    m_inRunSlice = true;
    m_stopSlice = false;

    /* Same reasoning as RunUntil: an exception here is part of the program, not an incident, and
       the first-chance mask would pause the whole emulator over it. Unlike RunUntil it is not
       reported, the guest's own handler deals with it and the slice carries on. */
    auto& debugSettings = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>();
    const uint32_t savedFirstChance = debugSettings.get<PCSX::Emulator::DebugSettings::FirstChanceException>();
    debugSettings.get<PCSX::Emulator::DebugSettings::FirstChanceException>() = 0;
    /* m_inISR is left alone: unlike RunUntil this doesn't listen for exceptions, so it is the
       guest's own state, entered and left by its handlers, and the next slice inherits it. */
    auto& mem = *PCSX::g_emulator->m_mem;
    const uint64_t violationsBefore = mem.m_sandboxViolations;
    mem.m_sandbox = sandbox;

    struct HandBack {
        std::function<void()> f;
        ~HandBack() { f(); }
    } handBack{[&]() {
        debugSettings.get<PCSX::Emulator::DebugSettings::FirstChanceException>() = savedFirstChance;
        mem.m_sandbox = false;
        m_stopSlice = false;
        m_inRunSlice = false;
        m_inRunUntil = false;
    }};

    const uint64_t start = m_regs.cycle;
    // Saturated: a budget near UINT64_MAX would otherwise wrap to a deadline already behind us.
    const uint64_t deadline = (cycleBudget > UINT64_MAX - start) ? UINT64_MAX : start + cycleBudget;
    auto result = RunSliceResult::Cycles;
    /* A chain of branches each sitting in the previous one's delay slot is never clean, so the
       walk to the boundary has to give up somewhere. No real code comes close. */
    constexpr unsigned c_maxOvershoot = 4096;
    unsigned overshoot = 0;
    while (true) {
        if (m_stopSlice) result = RunSliceResult::Stopped;
        if ((result == RunSliceResult::Stopped) || (m_regs.cycle >= deadline)) {
            if (sliceIsClean()) break;
            if (++overshoot > c_maxOvershoot) {
                result = RunSliceResult::Unclean;
                break;
            }
        }
        /* Asked before execBlock touches anything, so a refused instruction is never fetched
           and leaves no trace. A load in flight from the instruction before it is retired, as
           RunUntil does: it would land after this one anyway, and the boundary is clean then.
           A refused delay slot can't be made clean without running it, so the branch stays
           pending in the cpu object; resuming on the same cpu finishes it. */
        if (sandbox && !mem.sandboxAllowsFetch(m_regs.pc)) [[unlikely]] {
            mem.m_sandboxViolations++;
            result = RunSliceResult::FetchViolation;
            if (!m_nextIsDelaySlot) {
                m_currentDelayedLoad ^= 1;
                flushCurrentDelayedLoad();
            }
            break;
        }
        execBlock<false, false, true>();
    }
    if (result != RunSliceResult::Unclean) {
        /* A multiply, divide or GTE command still running, and GTE register writes still
           queued, are state of the cpu object that the next program would inherit as a stall or
           a stale read. They are settled the way the interpreter settles a stall: the clock moves
           to the ready time and the register writes land. Those cycles are this slice's, so the
           caller's clock stays monotonic and the next program starts on an idle machine. */
        const uint64_t ready = std::max(m_regs.muldivReady, m_regs.gteReady);
        if (m_regs.cycle < ready) m_regs.cycle = ready;
        while (m_gtePendingCount) gteCommitOldest();
        assert(sliceIsClean() || (result == RunSliceResult::FetchViolation));
    }
    clean = sliceIsClean();
    spent = m_regs.cycle - start;
    // The slice was not paced, so its cycles are not a debt to sleep off once the machine runs.
    m_regs.previousCycles += spent;
    violations = mem.m_sandboxViolations - violationsBefore;
    return result;
}

// Called for the RAM a DMA writes to. DMA does not touch the i-cache, so the old code keeps running until a flush.
void InterpretedCPU::Clear(uint32_t Addr, uint32_t Size) {}

void InterpretedCPU::Shutdown() {}
void InterpretedCPU::SetPGXPMode(uint32_t pgxpMode) {
    switch (pgxpMode) {
        case 0:  // PGXP_MODE_DISABLED:
            s_pPsxBSC = s_psxBSC;
            s_pPsxSPC = s_psxSPC;
            s_pPsxREG = s_psxREG;
            s_pPsxCP0 = s_psxCP0;
            s_pPsxCP2 = s_psxCP2;
            s_pPsxCP2BSC = s_psxCP2BSC;
            break;
        case 1:  // PGXP_MODE_MEM:
            s_pPsxBSC = s_pgxpPsxBSCMem;
            s_pPsxSPC = s_psxSPC;
            s_pPsxREG = s_psxREG;
            s_pPsxCP0 = s_pgxpPsxCP0;
            s_pPsxCP2 = s_psxCP2;
            s_pPsxCP2BSC = s_pgxpPsxCP2BSC;
            break;
        case 2:  // PGXP_MODE_FULL:
            s_pPsxBSC = s_pgxpPsxBSC;
            s_pPsxSPC = s_pgxpPsxSPC;
            s_pPsxREG = s_psxREG;
            s_pPsxCP0 = s_pgxpPsxCP0;
            s_pPsxCP2 = s_psxCP2;
            s_pPsxCP2BSC = s_pgxpPsxCP2BSC;
            break;
    }

    // reset to ensure new func tables are used
    InterpretedCPU::Reset();
}

std::unique_ptr<PCSX::R3000Acpu> PCSX::Cpus::getInterpreted() {
    return std::unique_ptr<PCSX::R3000Acpu>(new InterpretedCPU());
}
