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

#include "core/psxemulator.h"
#include "core/r3000a.h"
#include "core/spulogger.h"
#include "spu/externals.h"
#include "spu/interface.h"

// The capture and decode-buffer walk (0x000-0xfff) passes (address & 0x3ff) / 2 once every
// 0x200 samples and only the sample clock moves it, so an IRQ address there is hit at a cycle
// known in advance. The mixer thread runs behind the CPU by a variable amount, so the CPU
// schedules that hit itself and mixes up to it there, rather than taking the IRQ whenever it
// next polls the mixer's flag. Um Jammer Lammy streams its guitar into the reverb work area
// from this IRQ and garbles when it arrives late (redux#2970). A transfer goes by the CPU's cycles
// alone, so the CPU does all of it.
void PCSX::SPU::impl::armEvents() {
    const uint64_t now = PCSX::g_emulator->m_cpu->m_regs.cycle;
    // One that the address has passed since stays owed, unless IRQ9 was turned off.
    if (!irqEnabled(m_ctrlShadow) || !m_transferIrqCycle || now < m_transferMatchCycle) findTransferIrq(now);
    // One more while the flag is up changes nothing, and only SPUCNT takes it down.
    if (irqFlagStays()) m_transferIrqCycle = 0;
    scheduleEvents();
}

void PCSX::SPU::impl::scheduleEvents() {
    auto& cpu = PCSX::g_emulator->m_cpu;
    const uint64_t now = cpu->m_regs.cycle;
    uint64_t next = UINT64_MAX;
    const uint32_t addr = static_cast<uint32_t>(spuIrq) << 3;
    if (irqEnabled(m_ctrlShadow) && addr < 0x1000 && !irqFlagStays()) {
        const uint64_t slot = (addr & 0x3ff) >> 1;
        // sampleAfter(now) is the first sample not produced yet; sample s is produced at s * cyclesPerSample.
        const uint64_t first = sampleAfter(now);
        uint64_t hit = first - (first % kCaptureRegionSamples) + slot;
        if (hit < first) hit += kCaptureRegionSamples;
        next = sampleToCycle(hit);
    }
    if (m_transferIrqCycle) next = std::min(next, m_transferIrqCycle);
    if (m_fifoMoving) next = std::min(next, m_transfer.landed);
    if (m_irqLookCycle) next = std::min(next, m_irqLookCycle);
    if (next == UINT64_MAX) {
        cpu->unschedule(Schedule::SPUIRQ);
    } else {
        cpu->schedule(Schedule::SPUIRQ, static_cast<uint32_t>(next > now ? next - now : 1));
    }
}

void PCSX::SPU::impl::eventDue() {
    const uint64_t now = PCSX::g_emulator->m_cpu->m_regs.cycle;
    settleTransfer(now);
    catchUp(now);
    if (PCSX::g_emulator->m_cpu->m_regs.spuInterrupt.exchange(false)) interrupt();
    raiseTransferIrq(now);
    if (m_irqLookCycle && now >= m_irqLookCycle) {
        const uint64_t none = m_mixerRunning.load() ? samplesWithoutIrq() : UINT64_MAX;
        m_irqLookCycle = none == UINT64_MAX ? 0 : sampleToCycle(m_mixPos + none);
    }
    // No register changed, so what armEvents() found still holds. Looking for it again from here would put an
    // address at rest off to a later sample, and with an event in every sample its IRQ9 would never come.
    if (irqFlagStays()) m_transferIrqCycle = 0;
    scheduleEvents();
}

void PCSX::SPU::impl::lookForIrq(uint64_t cycle) {
    m_irqLookCycle = irqEnabled(m_ctrlShadow) && !irqFlagStays() ? sampleToCycle(sampleAfter(cycle)) : 0;
    scheduleEvents();
}

// SPUSTAT is put together at the end of a sample, and so shows an IRQ9 there. The transfer address raises
// it for as long as it is exactly at the IRQ address, at rest too. It is compared along with each voice, so
// the last halfword of a sample leaves it for the next one.
void PCSX::SPU::impl::findTransferIrq(uint64_t now) {
    m_transferIrqCycle = 0;
    if (!irqEnabled(m_ctrlShadow)) return;
    const uint32_t left = m_transfer.left(now);
    const uint32_t from = m_transfer.kind == Transfer::Kind::None ? spuAddr : (m_transfer.end - left * 2);
    const uint32_t distance = ((static_cast<uint32_t>(spuIrq) << 3) - from) & Transfer::kAddressMask;
    if (distance == 0 && left == 0) {
        // At rest it has to be there until the sample is over.
        m_transferIrqCycle = m_transferMatchCycle = sampleToCycle(sampleAfter(Transfer::afterSlots(now, 1)));
        return;
    }
    if (distance == 0) {
        // With more to move, one voice is enough: the next one, or the one that takes the address on if that is
        // earlier. Between two blocks of a DMA it stays here for a while.
        const uint64_t leaves = m_transfer.landing(m_transfer.count - left + 1);
        m_transferMatchCycle = std::min(Transfer::afterSlots(now, 1), leaves);
        m_transferIrqCycle = sampleToCycle(sampleAfter(m_transferMatchCycle));
        return;
    }
    const uint32_t halfwords = distance / 2;
    if (halfwords > left) return;
    m_transferMatchCycle = Transfer::afterSlots(m_transfer.landing(m_transfer.count - left + halfwords), 1);
    m_transferIrqCycle = sampleToCycle(sampleAfter(m_transferMatchCycle));
}

void PCSX::SPU::impl::raiseTransferIrq(uint64_t cycle) {
    if (!m_transferIrqCycle || cycle < m_transferIrqCycle) return;
    m_transferIrqCycle = 0;
    // An acknowledge written before this has to go first.
    catchUp(cycle);
    if (!irqEnabled(m_ctrlShadow)) return;
    {
        std::lock_guard<std::mutex> lock(cbMtx);
        if (spuStat & StatusFlags::IRQFlag) return;
        spuStat |= StatusFlags::IRQFlag;
    }
    interrupt();
}

// Puts what a transfer by hand has moved by `cycle` into sound RAM.
void PCSX::SPU::impl::settleTransfer(uint64_t cycle) {
    if (!m_fifoMoving) return;
    const uint32_t n = m_fifoMoving - std::min(m_transfer.left(cycle), m_fifoMoving);
    if (!n) return;
    // The mixer reads sound RAM as it plays, so it has to be exactly here when it changes.
    catchUp(cycle);
    settleWalks(cycle);
    std::lock_guard<std::mutex> lock(cbMtx);
    for (uint32_t i = 0; i < n; i++) {
        g_emulator->m_spuLogger->log(SPULogger::Kind::PIOWrite, spuAddr, 2, m_fifo[i]);
        spuMem[spuAddr >> 1] = m_fifo[i];
        g_emulator->m_spuLogger->ramWritten(spuAddr, 2);
        spuAddr = (spuAddr + 2) & Transfer::kAddressMask;
    }
    m_fifoMoving -= n;
    m_fifoCount -= n;
    std::copy(m_fifo + n, m_fifo + n + m_fifoCount, m_fifo);
    lookForIrq(cycle);
}

// 1F801DA8h: 32 halfwords fit, and the DMA modes take none from the CPU.
void PCSX::SPU::impl::pushFifo(uint16_t val, uint64_t cycle) {
    settleTransfer(cycle);
    if ((m_ctrlShadow & ControlFlags::RAMTransferModeMask) >= ControlFlags::TransferDMAWrite) return;
    if (m_fifoCount == Transfer::kFifoSize) return;
    // A transfer by hand that is still running takes this one along. Otherwise it waits for SPUCNT.
    m_fifo[m_fifoCount++] = val;
    if (!m_fifoMoving) return;
    m_fifoMoving++;
    m_transfer.count++;
    m_transfer.end = (m_transfer.end + 2) & Transfer::kAddressMask;
    m_transfer.landed = m_transfer.landing(m_transfer.count);
    armEvents();
}

// The last n halfwords of a DMA write have not landed yet: puts back what was there, and hands them over.
bool PCSX::SPU::impl::takeBack(uint32_t n, uint16_t* to, uint64_t cycle) {
    if (!n || n > m_replacedCount) return false;
    catchUp(cycle);
    settleWalks(cycle);
    std::lock_guard<std::mutex> lock(cbMtx);
    for (uint32_t i = n; i-- > 0;) {
        spuAddr = (spuAddr - 2) & Transfer::kAddressMask;
        to[i] = spuMem[spuAddr >> 1];
        spuMem[spuAddr >> 1] = m_replaced[(spuAddr >> 1) % Transfer::kFifoSize];
        g_emulator->m_spuLogger->ramWritten(spuAddr, 2);
    }
    m_replacedCount = 0;
    return true;
}

// What has not moved yet goes to, or comes from, the new address.
void PCSX::SPU::impl::setTransferAddress(uint32_t address, uint64_t cycle) {
    settleTransfer(cycle);
    const uint32_t left = m_transfer.left(cycle);
    uint16_t tail[Transfer::kFifoSize];
    if (m_transfer.kind == Transfer::Kind::Write && takeBack(left, tail, cycle)) {
        spuAddr = address;
        writeDMAMem(tail, left);
    } else {
        if (m_transfer.kind == Transfer::Kind::Read) {
            // The FIFO keeps what it has read from the old one, and the next DMA gets that first.
            const uint32_t ahead = Transfer::kFifoSize - std::min(left, Transfer::kFifoSize);
            uint16_t kept[Transfer::kFifoSize];
            readDMAMem(kept, ahead);
            std::copy(kept, kept + ahead, m_fifo);
            m_fifoCount = ahead;
        }
        spuAddr = address;
        m_replacedCount = 0;
    }
    m_transfer.end = (address + left * 2) & Transfer::kAddressMask;
    armEvents();
}

// SPUCNT bits 5-4. Every write of 1 starts emptying the FIFO, the same value again too, and what that
// started goes on when the mode goes back to stop. The DMA modes throw the FIFO away.
void PCSX::SPU::impl::setTransferMode(uint16_t ctrl, uint64_t cycle) {
    settleTransfer(cycle);
    const uint16_t mode = ctrl & ControlFlags::RAMTransferModeMask;
    const uint16_t before = m_ctrlShadow & ControlFlags::RAMTransferModeMask;
    auto& t = m_transfer;
    if (mode != before) {
        const uint32_t left = t.left(cycle);
        if (t.kind == Transfer::Kind::Read) {
            // The SPU has read ahead, and goes on from there.
            spuAddr = t.address(cycle);
            m_fifoCount = 0;
            t = {};
        } else if (t.kind == Transfer::Kind::Write && left) {
            // The end of a DMA write is still in the FIFO after CHCR is idle, and a stop loses it.
            uint16_t lost[Transfer::kFifoSize];
            takeBack(left, lost, cycle);
            t = {};
        }
        m_replacedCount = 0;
        if (mode >= ControlFlags::TransferDMAWrite) {
            m_fifoCount = m_fifoMoving = 0;
            if (t.kind == Transfer::Kind::Manual) t = {};
        }
        if (mode == ControlFlags::TransferDMARead) {
            t = {Transfer::Kind::Read,
                 cycle,
                 Transfer::kFifoSize,
                 0,
                 0,
                 (spuAddr + Transfer::kFifoSize * 2) & Transfer::kAddressMask};
            t.landed = t.landing(t.count);
            t.since = cycle;
        }
    }
    if (mode == ControlFlags::TransferManual && m_fifoCount && !m_fifoMoving) {
        m_fifoMoving = m_fifoCount;
        t = {Transfer::Kind::Manual, cycle, m_fifoCount, 0, 0, (spuAddr + m_fifoCount * 2) & Transfer::kAddressMask};
        t.landed = t.landing(t.count);
        t.since = cycle;
    }
}

// SPUSTAT bits 10 to 7 and 5 to 0, as they were at the end of the last sample.
uint16_t PCSX::SPU::impl::transferStatus(uint64_t cycle) const {
    const uint64_t shown = sampleToCycle(cycleToSample(cycle));
    const uint16_t ctrl = m_ctrlCycle < shown ? m_ctrlShadow : m_ctrlBefore;
    uint16_t stat = ctrl & StatusFlags::SPUModeMask;
    const bool busy = m_transfer.busy(shown);
    if (busy && m_transfer.kind == Transfer::Kind::Manual) stat |= StatusFlags::DMABusy;
    if (!(ctrl & ControlFlags::Enable)) return stat;
    switch (ctrl & ControlFlags::RAMTransferModeMask) {
        case ControlFlags::TransferDMAWrite:
            if (!busy) stat |= StatusFlags::DMARWRequest | StatusFlags::DMAWriteRequest;
            break;
        case ControlFlags::TransferDMARead:
            if (!busy) stat |= StatusFlags::DMARWRequest | StatusFlags::DMAReadRequest;
            break;
    }
    return stat;
}

// SPU RAM -> Main RAM DMA.
void PCSX::SPU::impl::readDMAMem(uint16_t* mainMem, int size) {
    // The mixer writes the capture and reverb areas as it plays, and it runs behind the CPU:
    // bring it up to this cycle first.
    catchUp(PCSX::g_emulator->m_cpu->m_regs.cycle);
    // Always lock: the mixer thread writes the capture areas of spuMem under cbMtx,
    // and deciding from an unlocked read of mixIrqAddress would itself be a race.
    std::lock_guard<std::mutex> lock(cbMtx);

    // Halfwords the FIFO has from before TSA was written come first.
    const int kept = std::min<int>(size, m_transfer.kind == Transfer::Kind::Read ? m_fifoCount : 0);
    if (kept) {
        mainMem = std::copy(m_fifo, m_fifo + kept, mainMem);
        std::copy(m_fifo + kept, m_fifo + m_fifoCount, m_fifo);
        m_fifoCount -= kept;
    }
    for (int i = kept; i < size; i++) {
        // Copy 2 bytes.
        *mainMem++ = spuMem[spuAddr >> 1];
        // Increment the SPU address and wrap around.
        spuAddr = (spuAddr + 2) & 0x7ffff;
    }
}

void PCSX::SPU::impl::lockSPURAM() { cbMtx.lock(); }
void PCSX::SPU::impl::unlockSPURAM() { cbMtx.unlock(); }

void PCSX::SPU::impl::resetCaptureBuffer() {
    // The capture buffers are always live: hardware writes them continuously and
    // raises the IRQ whenever the write reaches SPU_IRQ_ADDR. Nothing about that is
    // optional, so the cursor is always armed.
    // Everything below is shared with the mixer thread (MainThread), so hold cbMtx.
    std::lock_guard<std::mutex> lock(cbMtx);
    mixIrqAddress = spuRamBase;
    memset(captureBuffer.CDCapLeft, 0, sizeof(captureBuffer.CDCapLeft));
    memset(captureBuffer.CDCapRight, 0, sizeof(captureBuffer.CDCapRight));
    captureBuffer.endIndex = 0;
    captureBuffer.startIndex = 0;
    // The capture write positions follow the mixer's sample clock and are not reset here.
    // A reset restarts the CPU cycle count, which these are cycles of.
    forgetTransfer();
    m_ctrlCycle = 0;
}

// How long the CPU's side of a DMA block takes, from the last halfword before it, at the DEV4 timing that
// games use. A small enough block is there in time for the next one. CHCR goes idle a little later still.
// From blocks of 1 to 128 words, 128 words in all, and from long transfers: 607 blocks of a write take 672250
// cycles (SCPH-1001, 5501, 7001).
static constexpr uint32_t blockCycles(uint32_t words, bool toSpu) {
    return toSpu ? std::max(words * 17 / 4, 16u) - 16 : words * 33 / 4;
}
static constexpr uint32_t idleCycles(bool toSpu) { return toSpu ? 44 : 32; }

void PCSX::SPU::impl::forgetTransfer() {
    m_transfer = {};
    m_fifoCount = m_fifoMoving = m_replacedCount = 0;
    m_transferIrqCycle = 0;
    m_irqLookCycle = 0;
}

uint32_t PCSX::SPU::impl::dmaStarted(uint32_t blocks, uint32_t blockWords, bool toSpu) {
    if (!blocks || !blockWords) return 1;
    const uint64_t now = PCSX::g_emulator->m_cpu->m_regs.cycle;
    const uint32_t block = std::min(blockWords * 2, Transfer::kFifoSize);
    Transfer t;
    t.kind = toSpu ? Transfer::Kind::Write : Transfer::Kind::Read;
    // It waits for what is still on its way: the first block of a read, or the end of the write before.
    const auto& before = m_transfer;
    const bool waits = before.kind == (toSpu ? Transfer::Kind::Write : Transfer::Kind::Read) && before.landed > now;
    t.start = waits ? before.landed : now;
    t.since = waits ? before.since : now;
    // And an IRQ address on the way there still counts.
    if (waits && m_transferIrqCycle && m_transferMatchCycle <= before.landed) m_transferMatchCycle = now;
    t.count = blocks * block;
    t.block = block;
    t.refill = blockCycles(blockWords, toSpu);
    t.end = (spuAddr + (toSpu ? 0 : (Transfer::kFifoSize - m_fifoCount) * 2)) & Transfer::kAddressMask;
    t.landed = t.landing(t.count);
    m_transfer = t;
    armEvents();
    return static_cast<uint32_t>(t.landing(t.count - block) + t.refill + idleCycles(toSpu) - now);
}

// Main RAM -> SPU RAM DMA.
void PCSX::SPU::impl::writeDMAMem(uint16_t* mainMem, int size) {
    // The mixer reads sound RAM as it plays: it has to have played everything before this
    // cycle from the old contents.
    catchUp(PCSX::g_emulator->m_cpu->m_regs.cycle);
    settleWalks(PCSX::g_emulator->m_cpu->m_regs.cycle);
    std::lock_guard<std::mutex> lock(cbMtx);
    g_emulator->m_spuLogger->ramWritten(spuAddr, size * 2);

    for (int i = 0; i < size; i++) {
        // Copy 2 bytes.
        m_replaced[(spuAddr >> 1) % Transfer::kFifoSize] = spuMem[spuAddr >> 1];
        m_replacedCount = std::min(m_replacedCount + 1, Transfer::kFifoSize);
        spuMem[spuAddr >> 1] = *mainMem++;
        // Increment the SPU address and wrap around.
        spuAddr = (spuAddr + 2) & 0x7ffff;
    }
    lookForIrq(PCSX::g_emulator->m_cpu->m_regs.cycle);
}
