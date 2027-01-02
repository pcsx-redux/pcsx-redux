/***************************************************************************
 *   Copyright (C) 2010 by Blade_Arma                                      *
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

#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"

namespace PCSX {

struct SaveStateWrapper;

class Counters {
  private:
    static inline void setIrq(uint32_t irq) { g_emulator->m_mem->setIRQ(irq); }
    uint32_t readCounterInternal(uint32_t index);
    void writeCounterInternal(uint32_t index, uint32_t value, int64_t startAdjust = 0, bool changed = true);
    // Cycles a counter sits at 0 after a reset on target before counting again. Measured as 2 on
    // the system clock for all three timers (period target + 2); 0 on sysclock/8 and the dotclock.
    uint32_t resetDwell(uint32_t index) const {
        return (index < 3 && m_rcnts[index].rate == 1 && m_rcnts[index].rateDen == 1) ? 2 : 0;
    }
    // A counter ticks every rate / rateDen CPU cycles. Only the dotclock has a fractional rate.
    void setRate(uint32_t index, uint32_t rate, uint32_t rateDen = 1) {
        m_rcnts[index].rate = rate;
        m_rcnts[index].rateDen = rateDen;
    }
    // The counter's exact start is cycleStart - startFrac / rateDen CPU cycles.
    // CPU cycles after cycleStart until the counter reaches `ticks`.
    uint64_t ticksToCycles(uint32_t index, uint64_t ticks) const {
        const auto& r = m_rcnts[index];
        if (r.rateDen <= 1) return ticks * r.rate;
        const uint64_t span = ticks * r.rate;
        if (span <= r.startFrac) return 0;
        return (span - r.startFrac + r.rateDen - 1) / r.rateDen;
    }
    // Ticks counted `cycles` CPU cycles after cycleStart.
    uint64_t cyclesToTicks(uint32_t index, uint64_t cycles) const {
        const auto& r = m_rcnts[index];
        if (r.rateDen <= 1) return cycles / r.rate;
        return (cycles * r.rateDen + r.startFrac) / r.rate;
    }
    // Move the exact start forward by `ticks`, keeping the fraction of a cycle.
    void advanceStart(uint32_t index, uint64_t ticks) {
        auto& r = m_rcnts[index];
        if (r.rateDen <= 1) {
            r.cycleStart += ticks * r.rate;
            return;
        }
        const uint64_t span = ticks * r.rate - r.startFrac;
        const uint64_t whole = (span + r.rateDen - 1) / r.rateDen;
        r.cycleStart += whole;
        r.startFrac = uint32_t(whole * r.rateDen - span);
    }
    // Pick the next event from the count. `changed` says that the count or the target just became what it is,
    // which hits when the two are equal.
    void scheduleEvent(uint32_t index, uint32_t value, bool changed);
    // Guest writes to counter 1 on the hblank clock count from the last hblank edge.
    void anchorToHblank(uint32_t index);

    void set();
    // Run the event a counter is due, and with a reset on target the whole periods that ended by `limit`.
    void reset(uint32_t index, uint64_t limit);
    // Run a counter's events up to a cycle.
    void fireUpTo(uint32_t index, uint64_t limit);
    void requestIrq(uint32_t index, uint16_t condition);
    void calculateHsync();
    uint32_t nextLineLength();
    uint32_t wholeCyclesPerLine() const { return m_lineNum / m_lineDen; }
    void recalculateRate(uint32_t index);

    struct Rcnt {
        uint16_t mode, target;
        uint32_t rate, irq, counterState, irqState;
        uint32_t rateDen = 1, startFrac = 0;
        // Gate modes: the count stands still from holdFrom on when it is set. blankEnd is when the
        // hblank in progress ends, for counter 0 with its gate enabled, and 0 once it has.
        uint64_t blankEnd = 0, holdFrom = 0;
        uint64_t cycle, cycleStart;
        uint32_t gateStarted;  // Gate mode 3: the first blanking has ended, counter is free running
    };

    // Gate mode helpers - derived from mode register, not stored
    static bool isGateEnabled(uint32_t index, uint16_t mode) { return (index <= 1) && (mode & RcSyncEnable); }
    static uint8_t gateSyncMode(uint16_t mode) { return (mode >> 1) & 3; }

    enum {
        RcSyncEnable = 0x0001,       // 0    Sync/gate enable
        Rc2Disable = 0x0001,         // 0    Timer 2: modes 0,3 = stop counter
        RcSyncMode0 = 0x0002,        // 1    Sync mode bit 0
        RcSyncMode1 = 0x0004,        // 2    Sync mode bit 1
        RcCountToTarget = 0x0008,    // 3
        RcIrqOnTarget = 0x0010,      // 4
        RcIrqOnOverflow = 0x0020,    // 5
        RcIrqRegenerate = 0x0040,    // 6
        RcIrqToggle = 0x0080,        // 7    IRQ toggle mode (0=pulse, 1=toggle bit10)
        Rc0PixelClock = 0x0100,      // 8    dotclock (varies with GPU hres)
        Rc1HSyncClock = 0x0100,      // 8
        Rc2Unknown8 = 0x0100,        // 8    ?
        Rc0Unknown9 = 0x0200,        // 9    ?
        Rc1Unknown9 = 0x0200,        // 9    ?
        Rc2OneEighthClock = 0x0200,  // 9
        RcIrqRequest = 0x0400,       // 10   Interrupt request flag (0 disabled or during int, 1 request)
        RcCountEqTarget = 0x0800,    // 11
        RcOverflow = 0x1000,         // 12
        RcUnknown13 = 0x2000,        // 13   ? (always zero)
        RcUnknown14 = 0x4000,        // 14   ? (always zero)
        RcUnknown15 = 0x8000         // 15   ? (always zero)
    };

    static const uint32_t CounterQuantity = 4;
    static const uint32_t CountToOverflow = 0;
    static const uint32_t CountToTarget = 1;
    // Reset on a target of 0: the count stays at 0, without another hit.
    static const uint32_t StuckAtZero = 2;

    static const uint16_t JITTER_FLAGS = (Rc2OneEighthClock | RcIrqRegenerate | RcCountToTarget);

    Rcnt m_rcnts[CounterQuantity];

    // The scanline the beam is on, 0 at the top of the frame. A frame is 263 lines in NTSC and 314
    // in PAL, GP1(08h).3; with the interlace bit, GP1(08h).5, it is 262 or 312 lines plus the field
    // flag, which then toggles on its last line. A frame that misses its end goes on to line 1023, see
    // FrameEnd. Vblank is a level, set when the line reaches GP1(07h) Y2 and cleared when it reaches
    // Y1; the IRQ is its rising edge, so a Y2 past the last line raises none, and neither does one on
    // the extra line of an interlaced long field. Measured on v0 and v2 GPUs, NTSC and PAL.
    uint32_t m_hSyncCount = 0;
    // The current line is the frame's last: the next hblank starts line 0.
    bool m_lastLine = false;
    // How the current frame ends when interlace was switched on near its end: as a progressive one, or not before
    // the line counter wraps at 1023. The field flag doesn't toggle in either case.
    enum class FrameEnd : uint8_t { Normal, Progressive, Missed };
    FrameEnd m_frameEnd = FrameEnd::Normal;
    bool m_inVBlank = true;
    // The emulator's frame (Emulator::vsync()) ran this frame. It runs at the vblank IRQ, or when a
    // frame without one ends, so the display keeps updating whatever the guest does with Y2.
    bool m_framePresented = false;
    void startLine();
    void vblankEdge();
    uint32_t m_audioFrames = 0;
    // How far the CPU may trail the audio clock, in 44.1kHz frames (250ms).
    static constexpr int32_t kMaxAudioLagFrames = 44100 / 4;

    uint32_t m_HSyncTotal[PCSX::Emulator::PSX_TYPE_PAL + 1];  // 2
    // A scanline lasts m_lineNum / m_lineDen CPU cycles, which is not a whole number. Each line
    // gets the floor or the ceiling, and m_lineRemainder carries the fraction to the next one.
    uint64_t m_lineNum = 1, m_lineDen = 1, m_lineRemainder = 0;
    // When the hblank that starts at a cycle ends: at once without any, never with kEndlessBlank.
    static constexpr uint64_t kEndlessBlank = ~uint64_t(0);
    uint64_t hblankEnd(uint64_t start) const;
    // The start of the current line when GP1(06h) leaves it without an hblank edge, else 0. Counter 1
    // stands still on the hblank clock then.
    uint64_t m_noHblankFrom = 0;
    // The cycle a counter stands still from, or 0.
    uint64_t heldFrom(uint32_t index) const {
        const uint64_t hold = m_rcnts[index].holdFrom;
        if ((index != 1) || !m_noHblankFrom || !(m_rcnts[1].mode & Rc1HSyncClock)) return hold;
        return hold ? std::min(hold, m_noHblankFrom) : m_noHblankFrom;
    }
    // The CPU cycle a counter counts up to: its gate can have stopped it earlier.
    uint64_t gatedCycle(uint32_t index) const;
    void blankingStarts(uint32_t index, uint64_t when);
    void blankingEnds(uint32_t index, uint64_t when);
    // Start the count from 0 at a cycle that can lie before the current one.
    void startCounterAt(uint32_t index, uint64_t when);
    // A counter held by its gate cannot reach an event past the hold.
    bool eventHeld(uint32_t index) const {
        const auto& r = m_rcnts[index];
        if (r.counterState == StuckAtZero) return true;
        const uint64_t hold = heldFrom(index);
        return hold && (r.cycleStart + r.cycle > hold);
    }

  public:
    uint64_t m_psxNextCounter;
    bool m_pollSIO1 = false;
    void init();
    void update();

    void writeCounter(uint32_t index, uint32_t value);
    void writeMode(uint32_t index, uint32_t value);
    void writeTarget(uint32_t index, uint32_t value);

    uint32_t readCounter(uint32_t index);
    uint32_t readMode(uint32_t index);
    uint32_t readTarget(uint32_t index);
    // The value a guest read of the counter would return right now, without
    // updating any counter state, so debugger views can call it.
    uint32_t peekCounter(uint32_t index);
    // The mode register, with the flags a guest read would clear left alone.
    uint32_t peekMode(uint32_t index) const { return m_rcnts[index].mode; }

    // Brings the scanline position up to date, then returns the current line. Only call from the
    // CPU side: it can raise the vblank IRQ.
    uint32_t scanline();
    // To call before GP1(08h) is written.
    void displayModeWritten(uint32_t value);
    // GP1(00h): the line restarts, a line before line 0, so the next vblank IRQ comes Y2 + 1 lines
    // later; a reset outside vblank enters it and raises the IRQ at once. Measured on v0 and v2.
    void gpuReset();
    uint32_t cyclesPerLine() const { return wholeCyclesPerLine(); }

    void serialize(SaveStateWrapper*);
    void deserialize(const SaveStateWrapper*);
};

}  // namespace PCSX
