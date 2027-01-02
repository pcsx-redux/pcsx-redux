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

/*
 * Internal PSX counters.
 */

#include "core/psxcounters.h"

#include <algorithm>
#include <numeric>

#include "core/debug.h"
#include "core/gpu.h"
#include "core/sio1.h"
#include "fmt/printf.h"
#include "spu/interface.h"

template <typename... Args>
void verboseLog(int32_t level, const char *str, const Args &...args) {}

inline uint64_t PCSX::Counters::gatedCycle(uint32_t index) const {
    const uint64_t cycle = PCSX::g_emulator->m_cpu->m_regs.cycle;
    const uint64_t hold = heldFrom(index);
    return hold ? std::min(cycle, hold) : cycle;
}

inline void PCSX::Counters::writeCounterInternal(uint32_t index, uint32_t value, int64_t startAdjust, bool changed) {
    if (value > 0xffff) {
        verboseLog(1, "[RCNT %i] writeCounter > 0xffff: %x\n", index, value);
        value &= 0xffff;
    }

    // The reset still stands, and the write is lost.
    if (m_rcnts[index].counterState == StuckAtZero) return;
    // Anchor to the same gated time readCounterInternal samples, so a write reads back as written.
    m_rcnts[index].cycleStart = gatedCycle(index);
    m_rcnts[index].startFrac = 0;
    m_rcnts[index].cycleStart -= ticksToCycles(index, value);
    // A positive adjust puts cycleStart in the future: the counter reads 0 until then.
    m_rcnts[index].cycleStart += startAdjust;
    scheduleEvent(index, value, changed);
}

void PCSX::Counters::anchorToHblank(uint32_t index) {
    // On the hblank clock, counter 1 ticks on each hblank edge, so a write mid-line counts from
    // the last edge: the first tick after it comes at the next hblank, not a whole line later.
    if (index != 1 || !(m_rcnts[1].mode & Rc1HSyncClock)) return;
    const uint64_t now = PCSX::g_emulator->m_cpu->m_regs.cycle;
    if (now > m_rcnts[3].cycleStart) m_rcnts[1].cycleStart -= now - m_rcnts[3].cycleStart;
}

void PCSX::Counters::scheduleEvent(uint32_t index, uint32_t value, bool changed) {
    // The target is hit when the count becomes equal to it, by counting or by a write to either one. The wrap
    // comes one tick after FFFFh, so a target of FFFFh is hit just before the overflow. Past the target the
    // counter runs on to the wrap, also with the reset on target enabled. Writing what was there already is
    // no hit. Measured on SCPH-1000, 1001, 5501 and 7001.
    if (value < m_rcnts[index].target || (changed && value == m_rcnts[index].target)) {
        m_rcnts[index].cycle = ticksToCycles(index, m_rcnts[index].target);
        m_rcnts[index].counterState = CountToTarget;
    } else {
        m_rcnts[index].cycle = ticksToCycles(index, 0x10000);
        m_rcnts[index].counterState = CountToOverflow;
    }
    verboseLog(5, "[RCNT %i] scount: %x\n", index, value);
}

inline uint32_t PCSX::Counters::readCounterInternal(uint32_t index) {
    if (m_rcnts[index].counterState == StuckAtZero) return 0;
    uint64_t count = gatedCycle(index);
    // The start can lie before cycle 0, or after now: still in the post-reset dwell.
    if (int64_t(count - m_rcnts[index].cycleStart) < 0) return 0;
    count -= m_rcnts[index].cycleStart;

    // The reset event is only processed between blocks, so a read can land after the
    // counter reached its target but before reset() ran. Report what the hardware shows
    // there: the target for that one cycle, then the dwell, then the new count.
    if (m_rcnts[index].counterState == CountToTarget && (m_rcnts[index].mode & RcCountToTarget)) {
        const uint64_t span = ticksToCycles(index, m_rcnts[index].target);
        if (count > span) {
            if (span == 0) return 0;
            const uint64_t dwell = resetDwell(index);
            const uint64_t over = (count - span) % (span + dwell);
            if (over < dwell) return 0;
            return cyclesToTicks(index, over - dwell) & 0xffff;
        }
    }
    count = cyclesToTicks(index, count);

    if (count > 0xffff) {
        verboseLog(1, "[RCNT %i] readCounter > 0xffff: %x\n", index, count);
        count &= 0xffff;
    }

    return count;
}

void PCSX::Counters::set() {
    m_psxNextCounter = PCSX::g_emulator->m_cpu->m_regs.cycle;
    uint64_t next = 0x7fffffffffffffff;

    for (int i = 0; i < CounterQuantity; ++i) {
        if (eventHeld(i)) continue;
        // Without an interrupt the event only shows in the registers. Any access to them updates first, and
        // so does every line.
        if ((i < 3) && !(m_rcnts[i].mode & (RcIrqOnTarget | RcIrqOnOverflow))) continue;
        int64_t countToUpdate = m_rcnts[i].cycle - (m_psxNextCounter - m_rcnts[i].cycleStart);

        if (countToUpdate < 0) {
            next = 0;
            break;
        }

        if (countToUpdate < (int64_t)next) {
            next = countToUpdate;
        }
    }
    if (m_rcnts[0].blankEnd) {
        const uint64_t end = m_rcnts[0].blankEnd;
        next = std::min(next, end > m_psxNextCounter ? end - m_psxNextCounter : 0);
    }

    m_psxNextCounter += next;
}

void PCSX::Counters::reset(uint32_t index, uint64_t limit) {
    auto &rcnt = m_rcnts[index];

    if (rcnt.counterState == CountToOverflow) {
        // Keep the sub-tick phase across the wrap, as for the target reset below.
        advanceStart(index, 0x10000);
        rcnt.mode |= RcOverflow;
        requestIrq(index, RcIrqOnOverflow);
        scheduleEvent(index, 0, true);
        return;
    }

    uint64_t hits = 1;
    if (!(rcnt.mode & RcCountToTarget)) {
        // The counter runs on through the target, so its start stays where it is. Counter 1 on hblanks
        // gets here up to a cycle before the hblank itself: the target still counts as reached.
        scheduleEvent(index, rcnt.target, false);
    } else if (rcnt.target == 0) {
        rcnt.counterState = StuckAtZero;
    } else {
        // Restart from the cycle the target was reached, keeping the sub-tick phase so a
        // late event does not stretch the period. On the system clock the counter then sits
        // at 0 for 2 more cycles, making the period target + 2 (measured on SCPH-1001, 5501
        // and 7001 for all three timers; timer 2's /8 source stays exactly 8 * target).
        const uint64_t dwell = resetDwell(index);
        advanceStart(index, rcnt.target);
        rcnt.cycleStart += dwell;
        // A short period can end several times before the CPU gets here. Every scanline has to be
        // seen, so counter 3 goes one at a time.
        const uint64_t hold = heldFrom(index);
        const uint64_t now = hold ? std::min(limit, hold) : limit;
        if ((index < 3) && (int64_t(now - rcnt.cycleStart) > 0)) {
            const uint64_t period = uint64_t(rcnt.target) * rcnt.rate + dwell * rcnt.rateDen;
            const uint64_t laps = ((now - rcnt.cycleStart) * rcnt.rateDen + rcnt.startFrac) / period;
            advanceStart(index, laps * rcnt.target);
            rcnt.cycleStart += laps * dwell;
            hits += laps;
        }
        scheduleEvent(index, 0, false);
    }

    rcnt.mode |= RcCountEqTarget;
    // Enough of them to see a toggled bit 10 fall, and to leave it as all of them would.
    if (hits > 3) hits = 2 + (hits & 1);
    while (hits--) requestIrq(index, RcIrqOnTarget);

    // On the system clock the count still gets from FFFFh to the wrap before the reset.
    if ((rcnt.mode & RcCountToTarget) && (rcnt.target == 0xffff) && resetDwell(index)) {
        rcnt.mode |= RcOverflow;
        requestIrq(index, RcIrqOnOverflow);
    }
}

void PCSX::Counters::fireUpTo(uint32_t index, uint64_t limit) {
    const auto due = [&]() {
        return !eventHeld(index) && (int64_t(limit - m_rcnts[index].cycleStart) >= int64_t(m_rcnts[index].cycle));
    };
    if (!due()) return;
    // The target and the overflow can be a tick apart. Anything beyond that is left to the next update.
    for (int events = 0; (events < 4) && due(); events++) reset(index, limit);
    set();
}

// The interrupt is the falling edge of mode bit 10. Without RcIrqToggle each hit is a pulse of two cycles, too
// short to show here. With it each hit inverts the bit, so the interrupt comes on every second one. One-shot
// stops after the first interrupt, whichever of the two conditions raised it, and leaves a toggled bit low.
// Measured on SCPH-1001, 5501 and 7001.
void PCSX::Counters::requestIrq(uint32_t index, uint16_t condition) {
    auto &rcnt = m_rcnts[index];
    if (!(rcnt.mode & condition)) return;
    if (rcnt.irqState && !(rcnt.mode & RcIrqRegenerate)) return;
    if (rcnt.mode & RcIrqToggle) {
        rcnt.mode ^= RcIrqRequest;
        if (rcnt.mode & RcIrqRequest) return;
    }
    verboseLog(3, "[RCNT %i] irq\n", index);
    setIrq(rcnt.irq);
    rcnt.irqState = true;
}

void PCSX::Counters::update() {
    const uint64_t cycle = PCSX::g_emulator->m_cpu->m_regs.cycle;

    // The SPU mixes up to the CPU's cycle and no further, so let it have this one before
    // possibly blocking on the audio device below.
    g_emulator->m_spu->advanceTo(cycle);

    // Pacing is for the machine running in real time. Guest code that Lua runs on demand gets here
    // when it reads GPUSTAT or a counter, often with the emulation stopped, and so the audio clock
    // this waits on stopped too.
    if (!g_emulator->m_cpu->isRunningOnDemand()) {
        uint64_t prev = g_emulator->m_cpu->m_regs.previousCycles;
        uint64_t diff = cycle - prev;
        // Map elapsed CPU cycles to the realtime (1:1 emulated:hardware) audio-frame target. Emulation
        // speed is no longer controlled here: it lives entirely at the audio sink (SPU::Speed), which is
        // the master clock both this counter and the SPU thread pace against. 44100 == 4410000 / 100, and
        // the old Emulator::SettingScaler defaulted to 100, so this is byte-identical to the prior default.
        diff *= 44100;
        diff /= g_emulator->m_psxClockSpeed;
        uint32_t target = m_audioFrames + diff;
        // The CPU runs this many frames ahead of what the device has played, so the SPU, which
        // cannot mix past the CPU, has something buffered when the device asks for it.
        const uint32_t lead = g_emulator->m_spu->getLeadFrames();
        uint32_t newFrames = g_emulator->m_spu->getCurrentFrames() + lead;
        int32_t framesDiff = target - newFrames;
        if (framesDiff > 0) {
            // Consume only the cycles the whole frames above stand for. Dropping the fraction on
            // every wait ran the emulation slightly faster than realtime, and with the SPU unable
            // to mix ahead of the CPU, that surplus piles up in the audio queue as extra delay.
            g_emulator->m_cpu->m_regs.previousCycles = prev + diff * g_emulator->m_psxClockSpeed / 44100;
            g_emulator->m_spu->waitForGoal(target - lead);
            m_audioFrames = target;
        } else if (framesDiff < -kMaxAudioLagFrames) {
            // The host couldn't sustain the requested speed. Cap the debt, otherwise returning to 1x runs
            // the CPU unthrottled until it has caught up. Resetting it to zero would stall every update on
            // the next audio callback instead.
            g_emulator->m_cpu->m_regs.previousCycles = cycle;
            m_audioFrames = newFrames - kMaxAudioLagFrames;
        }
    }

    // The end of the hblank window acts on counter 0 after whatever the counter reached before it.
    const auto endHblank = [&]() {
        const uint64_t end = m_rcnts[0].blankEnd;
        if (!end || (cycle < end)) return;
        fireUpTo(0, end);
        m_rcnts[0].blankEnd = 0;
        blankingEnds(0, end);
        set();
    };
    endHblank();

    const auto fireCounters = [&]() {
        // The next hblank can stop or clear a gated counter, and it is the tick of counter 1 on the hblank
        // clock: an event past it waits until that is done.
        const uint64_t lineEnd = std::min(cycle, m_rcnts[3].cycleStart + m_rcnts[3].cycle);
        fireUpTo(0, isGateEnabled(0, m_rcnts[0].mode) ? lineEnd : cycle);
        fireUpTo(1, (isGateEnabled(1, m_rcnts[1].mode) || (m_rcnts[1].mode & Rc1HSyncClock)) ? lineEnd : cycle);
        fireUpTo(2, cycle);
    };
    fireCounters();
    // rcnt base.
    if (int64_t(cycle - m_rcnts[3].cycleStart) >= int64_t(m_rcnts[3].cycle)) {
        reset(3, cycle);
        // reset() scheduled the next line with this line's length; give it its own.
        m_rcnts[3].target = nextLineLength();
        m_rcnts[3].cycle = m_rcnts[3].target;
        // A damaged save state can have a target of 0, which reset() stops at.
        m_rcnts[3].counterState = CountToTarget;

        // Counter 1 on the hblank clock ticks every whole-cycle rate, while lines alternate
        // between two lengths. Re-anchor it on this hblank so it counts one tick per line.
        const uint64_t hblank = m_rcnts[3].cycleStart;
        const uint64_t blankEnd = hblankEnd(hblank);
        const bool hasEdges = (blankEnd != hblank) && (blankEnd != kEndlessBlank);
        if (m_noHblankFrom) {
            // The line that just ended had no hblank edge: the count goes on from this one as it was.
            const uint32_t count = readCounterInternal(1);
            m_noHblankFrom = hasEdges ? 0 : hblank;
            if (m_rcnts[1].mode & Rc1HSyncClock) {
                if (m_rcnts[1].holdFrom) m_rcnts[1].holdFrom = hblank;
                writeCounterInternal(1, count, int64_t(hblank) - int64_t(gatedCycle(1)), false);
            }
        } else {
            if ((m_rcnts[1].mode & Rc1HSyncClock) && !m_rcnts[1].holdFrom &&
                (int64_t(hblank - m_rcnts[1].cycleStart) >= 0) && (m_rcnts[1].counterState != StuckAtZero)) {
                const uint32_t count = cyclesToTicks(1, hblank - m_rcnts[1].cycleStart) & 0xffff;
                writeCounterInternal(1, count, int64_t(hblank) - int64_t(cycle), false);
            }
            if (!hasEdges) m_noHblankFrom = hblank;
        }
        set();

        if (isGateEnabled(0, m_rcnts[0].mode)) {
            const bool endless = m_rcnts[0].blankEnd == kEndlessBlank;
            if (blankEnd != hblank) {
                if (!endless) blankingStarts(0, hblank);
                m_rcnts[0].blankEnd = blankEnd;
            } else if (endless) {
                m_rcnts[0].blankEnd = hblank;
            }
            set();
            endHblank();
        }

        // SIO1 callback on hsync to process data
        if (m_pollSIO1) {
            PCSX::g_emulator->m_sio1->poll();
        }

        startLine();
        fireCounters();
    }
}

void PCSX::Counters::startLine() {
    auto &gpu = PCSX::g_emulator->m_gpu;
    if (m_lastLine) {
        m_lastLine = false;
        m_frameEnd = FrameEnd::Normal;
        m_hSyncCount = 0;
        if (!m_framePresented) PCSX::g_emulator->vsync();
        m_framePresented = false;
    } else {
        m_hSyncCount++;
    }

    const uint32_t mode = gpu->getStatusControl(8);
    const bool pal = mode & 0x08;
    const uint32_t shortField = pal ? 312 : 262;
    const bool interlaced = (mode & 0x20) && (m_frameEnd == FrameEnd::Normal);
    uint32_t length = pal ? 314 : 263;
    if (interlaced) length = shortField + (gpu->m_fieldFlag ? 1 : 0);
    if (m_frameEnd == FrameEnd::Missed) length = 1024;
    if (m_hSyncCount + 1 >= length) {
        m_lastLine = true;
        if (interlaced) gpu->m_fieldFlag = !gpu->m_fieldFlag;
    }

    // Vblank sets at Y2 and clears at Y1. With Y1 == Y2 the clear wins, and the IRQ never comes:
    // Y1=Y2=0 and Y1=Y2=80h raise none (measured on v2). The extra line of the long field matches no Y2: a Y2 of 106h
    // in NTSC or 138h in PAL raises no IRQ in either field (nugget tests/gpu/display-limits, v0 and v2).
    const auto [y1, y2] = gpu->verticalRange();
    if ((m_hSyncCount == y1) && m_inVBlank) {
        m_inVBlank = false;
        blankingEnds(1, m_rcnts[3].cycleStart);
        set();
    }
    const bool extraLine = interlaced && (m_hSyncCount >= shortField);
    if ((m_hSyncCount == y2) && (y2 != y1) && !m_inVBlank && !extraLine) {
        m_inVBlank = true;
        vblankEdge();
    }
}

void PCSX::Counters::vblankEdge() {
    setIrq(0x01);
    if (!m_framePresented) {
        m_framePresented = true;
        PCSX::g_emulator->vsync();
    }

    blankingStarts(1, m_rcnts[3].cycleStart);
    set();
}

// The gates of counter 0 follow hblank and those of counter 1 vblank. The count stands still while
// holdFrom is set. Measured on SCPH-1001, 5501 and 7001.
void PCSX::Counters::blankingStarts(uint32_t index, uint64_t when) {
    auto &rcnt = m_rcnts[index];
    if (!isGateEnabled(index, rcnt.mode)) return;
    switch (gateSyncMode(rcnt.mode)) {
        case 0:  // Stands still during blanking
            if (!rcnt.holdFrom) rcnt.holdFrom = when;
            break;
        case 2:  // Counts from 0 during blanking
            startCounterAt(index, when);
            break;
    }
}

void PCSX::Counters::blankingEnds(uint32_t index, uint64_t when) {
    auto &rcnt = m_rcnts[index];
    if (!isGateEnabled(index, rcnt.mode)) return;
    switch (gateSyncMode(rcnt.mode)) {
        case 0:
            if (rcnt.holdFrom) rcnt.cycleStart += when - rcnt.holdFrom;
            rcnt.holdFrom = 0;
            // On the hblank clock a write during blanking counts from the hblank before it. Blanking ends on an
            // hblank, and the next tick is a whole line later.
            if ((index == 1) && (rcnt.mode & Rc1HSyncClock) && (int64_t(when - rcnt.cycleStart) > 0)) {
                rcnt.cycleStart += (when - rcnt.cycleStart) % rcnt.rate;
            }
            break;
        case 1:  // Cleared at the end of blanking
            startCounterAt(index, when);
            break;
        case 2:  // Cleared, and 0 until the next blanking
            startCounterAt(index, when);
            rcnt.holdFrom = when;
            break;
        case 3:  // 0 until the first blanking ends, then runs free
            if (!rcnt.gateStarted) startCounterAt(index, when);
            rcnt.gateStarted = 1;
            break;
    }
}

void PCSX::Counters::startCounterAt(uint32_t index, uint64_t when) {
    // Clearing a count that stood at 0 is no hit for a target of 0.
    const bool changed = readCounterInternal(index) != 0;
    m_rcnts[index].holdFrom = 0;
    // The dotclock can have changed since the mode write.
    recalculateRate(index);
    writeCounterInternal(index, 0, int64_t(when) - int64_t(PCSX::g_emulator->m_cpu->m_regs.cycle), changed);
}

void PCSX::Counters::writeCounter(uint32_t index, uint32_t value) {
    verboseLog(2, "[RCNT %i] writeCounter: %x\n", index, value);

    update();
    // Like a mode write, this arms the one-shot interrupt again. A target write does not.
    m_rcnts[index].mode |= RcIrqRequest;
    m_rcnts[index].irqState = false;
    writeCounterInternal(index, value, 0, readCounterInternal(index) != value);
    anchorToHblank(index);
    set();
}

void PCSX::Counters::recalculateRate(uint32_t index) {
    uint16_t value = m_rcnts[index].mode;
    switch (index) {
        case 0:
            if (value & Rc0PixelClock) {
                // One dot is `divider` video cycles. The GPU mode sets the scanline's length in video
                // cycles (3412.5 NTSC, 3405 PAL), so a line holds that many / divider dots, while the
                // line's length in CPU cycles follows the emulated region. The rate is kept exact.
                static constexpr uint32_t dotclockDividers[] = {10, 8, 5, 4, 7, 7};
                static constexpr uint64_t kVideoCyclesPerLineX2[] = {6825, 6810};
                auto hres = PCSX::g_emulator->m_gpu->m_display.info.hres;
                auto videoMode = PCSX::g_emulator->m_gpu->m_display.info.mode;
                const uint64_t divider = dotclockDividers[static_cast<int>(hres)];
                const uint64_t videoX2 = kVideoCyclesPerLineX2[videoMode == GPU::CtrlDisplayMode::VM_PAL ? 1 : 0];
                uint64_t num = m_lineNum * 2 * divider;
                uint64_t den = m_lineDen * videoX2;
                const uint64_t g = std::gcd(num, den);
                num /= g;
                den /= g;
                // A rate under one CPU cycle per tick would break the cycle -> tick round trip.
                if (num < den) num = den;
                setRate(index, uint32_t(num), uint32_t(den));
            } else {
                setRate(index, 1);
            }
            break;
        case 1:
            if (value & Rc1HSyncClock) {
                // Whole cycles; update() re-anchors the phase on every hblank.
                setRate(index, wholeCyclesPerLine());
            } else {
                setRate(index, 1);
            }
            break;
        case 2:
            if (value & Rc2OneEighthClock) {
                setRate(index, 8);
            } else {
                setRate(index, 1);
            }
            // Timer 2 sync modes: 0,3 = stop counter; 1,2 = free run
            // Hardware verified (SCPH-5501): modes 0,3 produce delta=0, modes 1,2 run normally.
            if (value & Rc2Disable) {
                uint8_t syncMode = gateSyncMode(value);
                if (syncMode == 0 || syncMode == 3) {
                    setRate(index, 0xffffffff);
                }
            }
            break;
    }
}

void PCSX::Counters::writeMode(uint32_t index, uint32_t value) {
    verboseLog(1, "[RCNT %i] writeMode: %x\n", index, value);

    update();
    // The write clears the count, which is no hit when it was 0 already.
    const bool changed = readCounterInternal(index) != 0;
    // Bits 11 and 12 are flags that only a read clears, and 13 to 15 read as 0. The write sets bit 10.
    m_rcnts[index].mode = (m_rcnts[index].mode & (RcCountEqTarget | RcOverflow)) | (value & 0x03ff) | RcIrqRequest;
    m_rcnts[index].counterState = CountToOverflow;
    m_rcnts[index].irqState = false;
    m_rcnts[index].blankEnd = 0;
    m_rcnts[index].holdFrom = 0;

    recalculateRate(index);

    // Initialize gate state
    m_rcnts[index].gateStarted = 0;

    writeCounterInternal(index, 0, 0, changed);
    anchorToHblank(index);
    if (!changed && (value & RcCountToTarget) && (m_rcnts[index].target == 0)) {
        m_rcnts[index].counterState = StuckAtZero;
    }
    if (isGateEnabled(index, value)) {
        // The gates are levels: written during blanking, the counter starts out in it.
        const uint64_t now = PCSX::g_emulator->m_cpu->m_regs.cycle;
        bool blanking = m_inVBlank;
        if (index == 0) {
            const uint64_t end = hblankEnd(m_rcnts[3].cycleStart);
            blanking = now < end;
            if (blanking) m_rcnts[0].blankEnd = end;
        }
        const uint8_t syncMode = gateSyncMode(value);
        if ((syncMode == 3) || (syncMode == 0 && blanking) || (syncMode == 2 && !blanking)) {
            m_rcnts[index].holdFrom = now;
        }
    }
    set();
}

void PCSX::Counters::writeTarget(uint32_t index, uint32_t value) {
    verboseLog(1, "[RCNT %i] wtarget: %x\n", index, value);
    update();

    // The target is only 16 bits. To make sure of this, the 32-bit write handlers mask it with 0xFFFF
    // The count goes on undisturbed, prescaler phase included, also when the new target is below it.
    const uint32_t count = readCounterInternal(index);
    const bool changed = m_rcnts[index].target != value;
    m_rcnts[index].target = value;
    if (m_rcnts[index].counterState == StuckAtZero) {
        if (!changed) return;
        m_rcnts[index].counterState = CountToOverflow;
        writeCounterInternal(index, 0);
        anchorToHblank(index);
    } else {
        scheduleEvent(index, count, changed);
    }
    set();
}

uint32_t PCSX::Counters::readCounter(uint32_t index) {
    update();
    uint32_t count = readCounterInternal(index);

    // Parasite Eve 2 fix - artificial clock jitter based on PCSX::Emulator::BIAS
    // TODO: any other games depend on getting excepted value from RCNT?
    // PE2 decompresses a sector inside its CD ready callback and gives up on the load when timer 2
    // (mode 248h, system clock / 8, target FFFFh) reaches 28224, one sector at double speed. The
    // decompressor is plain code charged BIAS cycles per instruction here. The guard reads the reset
    // at target mode bit.
    if (index == 2 && (m_rcnts[index].mode & RcCountToTarget) &&
        (PCSX::g_emulator->settings.get<PCSX::Emulator::SettingRCntFix>() ||
         ((m_rcnts[index].mode & 0x2FF) == JITTER_FLAGS))) {
        /*
         *The problem is that...
         *
         *We generate too many cycles during PSX HW hardware operations.
         *
         *OR
         *
         *We simply count too many cycles here for RCNTs.
         *
         *OR
         *
         *RCNT implementation here is only 99% compatible. Assumed this since easities to fix (only PE2 known to be
         *affected).
         */
        static uint32_t clast = 0xffff;
        static uint64_t cylast = 0;
        uint64_t count1 = count;
        count /= PCSX::Emulator::BIAS;
        verboseLog(4, "[RCNT %i] rcountpe2: %x %x %x (%u)\n", index, count, count1, clast,
                   (PCSX::g_emulator->m_cpu->m_regs.cycle - cylast));
        cylast = PCSX::g_emulator->m_cpu->m_regs.cycle;
        clast = count;
    }

    verboseLog(2, "[RCNT %i] rcount: %x\n", index, count);
    return count;
}

uint32_t PCSX::Counters::peekCounter(uint32_t index) { return readCounterInternal(index); }

uint32_t PCSX::Counters::readMode(uint32_t index) {
    update();

    // The read clears the flags, but bit 11 stays while the count is on the target.
    uint16_t mode = m_rcnts[index].mode;
    m_rcnts[index].mode &= ~RcOverflow;
    if (readCounterInternal(index) != m_rcnts[index].target) m_rcnts[index].mode &= ~RcCountEqTarget;

    verboseLog(2, "[RCNT %i] rmode: %x\n", index, mode);
    return mode;
}

uint32_t PCSX::Counters::readTarget(uint32_t index) {
    verboseLog(2, "[RCNT %i] rtarget: %x\n", index, m_rcnts[index].target);
    return m_rcnts[index].target;
}

uint32_t PCSX::Counters::scanline() {
    update();
    return m_hSyncCount;
}

// Switching interlace near the end of a frame. Measured to about half a line on SCPH-1000, 3000, 7001, 9002 and
// DTL-H2700, without a change between NTSC and PAL in the same write.
void PCSX::Counters::displayModeWritten(uint32_t value) {
    update();
    auto &gpu = PCSX::g_emulator->m_gpu;
    const uint32_t old = gpu->getStatusControl(8);
    const bool on = value & 0x20;
    if ((on == bool(old & 0x20)) || ((old ^ value) & 0x08)) return;
    const bool pal = value & 0x08;
    const uint64_t sinceHblank = PCSX::g_emulator->m_cpu->m_regs.cycle - m_rcnts[3].cycleStart;
    const uint32_t half = sinceHblank * 2 >= m_rcnts[3].cycle ? 1 : 0;
    if (on) {
        // The line counter can miss the end of the frame. After that window the frame ends as a progressive one.
        if (m_frameEnd != FrameEnd::Normal) return;
        static constexpr struct {
            uint32_t from, to;
        } kHalfLines[2][2] = {{{2 * 261, 2 * 261 + 1}, {2 * 261 + 1, 2 * 262}},
                              {{2 * 311, 2 * 312 + 1}, {2 * 311 + 1, 2 * 313}}};
        const auto window = kHalfLines[pal ? 1 : 0][gpu->m_fieldFlag ? 1 : 0];
        const uint32_t now = m_hSyncCount * 2 + half;
        if (now < window.from) return;
        m_frameEnd = now < window.to ? FrameEnd::Missed : FrameEnd::Progressive;
        if (m_frameEnd == FrameEnd::Missed) m_lastLine = false;
    } else {
        // This frame ends as a progressive one. The field flag keeps the type of the frame up to the middle of line
        // 261, or 311 in PAL, and has the one of the next frame after that.
        const uint32_t decides = pal ? 311 : 261;
        if ((m_hSyncCount < decides) || (m_hSyncCount >= (pal ? 313 : 262))) return;
        if ((m_frameEnd == FrameEnd::Normal) && (m_hSyncCount == decides)) {
            const bool longField = !m_lastLine;
            gpu->m_fieldFlag = half ? !longField : longField;
        }
        m_frameEnd = FrameEnd::Normal;
        m_lastLine = false;
    }
}

void PCSX::Counters::gpuReset() {
    update();
    m_frameEnd = FrameEnd::Normal;
    m_rcnts[3].target = nextLineLength();
    writeCounterInternal(3, 0);
    m_hSyncCount = 262;
    m_lastLine = true;
    if (!m_inVBlank) {
        m_inVBlank = true;
        vblankEdge();
    }
    set();
}

uint32_t PCSX::Counters::nextLineLength() {
    m_lineRemainder += m_lineNum;
    const uint32_t length = m_lineRemainder / m_lineDen;
    m_lineRemainder %= m_lineDen;
    return length;
}

// Hblank is the part of a line outside the GP1(06h) range: 538 CPU cycles with the default range, 537 to 539
// on SCPH-1001 and 5501. X1 ends it and X2 starts it, so without one of them in the line it does not happen:
// none at all with X1 = X2 or X2 past the end of the line, and no end to it with X1 past the end. X1 above X2
// is a normal range that goes around the end of the line. Measured on SCPH-1000, 5501, 7001 and 9002.
uint64_t PCSX::Counters::hblankEnd(uint64_t start) const {
    static constexpr uint64_t kVideoCyclesPerLineX2[] = {6825, 6810};
    const auto &gpu = PCSX::g_emulator->m_gpu;
    const uint64_t line = kVideoCyclesPerLineX2[gpu->m_display.info.mode == GPU::CtrlDisplayMode::VM_PAL ? 1 : 0];
    const auto [x1, x2] = gpu->horizontalRange();
    if (x1 * 2 >= line) return kEndlessBlank;
    if ((x1 == x2) || (x2 * 2 >= line)) return start;
    const uint64_t length = x2 > x1 ? line - (x2 - x1) * 2 : (x1 - x2) * 2;
    return start + m_lineNum * length / (m_lineDen * line);
}

void PCSX::Counters::calculateHsync() {
    static constexpr uint32_t kLines[] = {263, 314};
    m_HSyncTotal[PCSX::Emulator::PSX_TYPE_NTSC] = kLines[PCSX::Emulator::PSX_TYPE_NTSC];
    m_HSyncTotal[PCSX::Emulator::PSX_TYPE_PAL] = kLines[PCSX::Emulator::PSX_TYPE_PAL];
    if (PCSX::g_emulator->config().VSyncWA) {
        m_HSyncTotal[PCSX::g_emulator->settings.get<PCSX::Emulator::SettingVideo>()] =
            m_HSyncTotal[PCSX::g_emulator->settings.get<PCSX::Emulator::SettingVideo>()] / PCSX::Emulator::BIAS;
#if 0
    } else if (PCSX::g_emulator->config().HackFix) {
        m_HSyncTotal[PCSX::g_emulator->settings.get<PCSX::Emulator::SettingVideo>()] =
            m_HSyncTotal[PCSX::g_emulator->settings.get<PCSX::Emulator::SettingVideo>()] + 1;
#endif
    }

    // A scanline is 3412.5 (NTSC) or 3405 (PAL) video cycles, on the console's own video clock,
    // 53.693175 MHz or 53.203425 MHz: 2152.55 or 2167.59 CPU cycles. Silicon reads 2152.51-2152.55
    // on SCPH-1000, 1001 and 5501 in NTSC mode, and 2167.53 on SCPH-9002 in PAL mode. A shortened
    // frame (VSyncWA) keeps the frame length and stretches its lines.
    static constexpr uint64_t kVideoCyclesPerLineX2[] = {6825, 6810};
    static constexpr uint64_t kVideoClock[] = {53693175, 53203425};
    const auto video = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingVideo>();
    m_lineNum = kVideoCyclesPerLineX2[video] * PCSX::g_emulator->m_psxClockSpeed * kLines[video];
    m_lineDen = 2 * kVideoClock[video] * m_HSyncTotal[video];
    const uint64_t g = std::gcd(m_lineNum, m_lineDen);
    m_lineNum /= g;
    m_lineDen /= g;
    m_lineRemainder = 0;
}

void PCSX::Counters::init() {
    calculateHsync();

    // A reset clears the CPU cycle, so gate timestamps from before it would freeze the counters.
    for (auto &rcnt : m_rcnts) {
        rcnt.blankEnd = 0;
        rcnt.holdFrom = 0;
        rcnt.counterState = CountToOverflow;
        rcnt.mode &= ~(RcCountEqTarget | RcOverflow);
    }
    m_noHblankFrom = 0;

    // rcnt 0.
    setRate(0, 1);
    m_rcnts[0].irq = 0x10;

    // rcnt 1.
    setRate(1, 1);
    m_rcnts[1].irq = 0x20;

    // rcnt 2.
    setRate(2, 1);
    m_rcnts[2].irq = 0x40;

    // rcnt base.
    setRate(3, 1);
    m_rcnts[3].mode = RcCountToTarget;
    m_rcnts[3].target = nextLineLength();

    for (int i = 0; i < CounterQuantity; ++i) {
        writeCounterInternal(i, 0, 0, false);
    }

    m_hSyncCount = 0;
    m_lastLine = false;
    m_frameEnd = FrameEnd::Normal;
    m_inVBlank = true;
    m_framePresented = false;
    m_audioFrames = PCSX::g_emulator->m_spu->getCurrentFrames();
    set();
}
