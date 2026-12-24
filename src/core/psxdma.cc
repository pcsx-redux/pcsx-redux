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

#include "core/psxdma.h"

#include "core/debug.h"
#include "core/gpu.h"
#include "core/mdec.h"
#include "core/psxhw.h"
#include "core/spulogger.h"
#include "spu/interface.h"

void spuInterrupt() {
    auto &mem = PCSX::g_emulator->m_mem;
    mem->clearDMABusy<4>();
    PCSX::g_emulator->m_hw->dmaServed(4);
    mem->dmaInterrupt<4>();
}

// How long a write DMA into sound RAM keeps CHCR busy. After each block the SPU raises its DMA
// request again only some 1000 cycles later, so a long upload takes frames, not microseconds. With
// 16-word blocks and the BIOS DEV4 timing, SCPH-1001 and SCPH-5501 keep CHCR busy about 150 cycles
// for one block and about 1109 more for each further block (607 blocks: 672k cycles).
static uint32_t spuWriteDMACycles(uint32_t blocks) { return blocks ? 150 + (blocks - 1) * 1109 : 1; }

// The SPU asks for a sync-1 DMA4 block while SPUCNT's transfer mode is DMA write (2) for a
// transfer into sound RAM, or DMA read (3) for one out of it. It asks for none while it is off.
static bool spuRequests(uint32_t chcr) {
    const uint16_t ctrl = PCSX::g_emulator->m_spu->getCtrl();
    if (!(ctrl & 0x8000)) return false;
    const unsigned mode = (ctrl >> 4) & 3;
    return (chcr & 1) ? mode == 2 : mode == 3;
}

// Moves the blocks left in BCR from MADR one at a time, re-reading direction and step from CHCR, so
// MADR and BCR rewritten while the channel waited between blocks take effect. A forced block (CHCR
// bit 28) taken while the transfer mode does not ask for it is read from RAM, MADR moves past it,
// and none of it reaches sound RAM (SCPH-1000, 5501, 7001).
static bool dma4Sync1(uint32_t chcr) {
    auto &mem = PCSX::g_emulator->m_mem;
    auto &spu = PCSX::g_emulator->m_spu;
    // MSAN addresses stay as they are, anything else has 24 bits.
    auto physical = [&](uint32_t addr) -> uint32_t {
        return (mem->msanInitialized() && PCSX::Memory::inMsanRange(addr)) ? (addr & 0xfffffffc) : (addr & 0xfffffc);
    };
    uint32_t madr = physical(mem->getMADR<4>());
    const uint32_t bcr = mem->getBCR<4>();
    const uint32_t bs = bcr & 0xffff;
    uint32_t blocks = bcr >> 16;
    const uint32_t step = (chcr & 2) ? uint32_t(-4) : 4u;
    const bool toSpu = chcr & 1;
    uint32_t moved = 0;
    spu->setDMAWaiting(false);

    // Returns false if the block runs out of the window, which stops the channel at that block.
    auto block = [&](bool lands) {
        if (lands) {
            PCSX::g_emulator->m_spuLogger->log(toSpu ? PCSX::SPULogger::Kind::DMAWrite : PCSX::SPULogger::Kind::DMARead,
                                               spu->getTransferAddr(), bs * 4, madr);
        }
        uint32_t i = 0;
        for (; lands && i < bs; i++) {
            const uint32_t addr = madr + i * step;
            if (!mem->dmaReaches(addr)) break;
            uint16_t *p = mem->getPointer<uint16_t>(addr);
            if (!p) continue;
            if (toSpu) {
                spu->writeDMAMem(p, 2);
            } else {
                spu->readDMAMem(p, 2);
                mem->msanDmaWrite(addr, 4);
                PCSX::g_emulator->m_cpu->Clear(addr, 1);
            }
        }
        if (i && PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                     .get<PCSX::Emulator::DebugSettings::Debug>()) {
            // A block that steps down covers its words ending at madr.
            const uint32_t low = (chcr & 2) ? madr - (i - 1) * 4 : madr;
            PCSX::g_emulator->m_debug->checkDMA(4, low, i * 4, !toSpu);
        }
        if (lands && (i < bs)) return false;
        madr += bs * step;
        blocks--;
        moved++;
        return true;
    };
    auto stop = [&]() {
        mem->setMADR<4>(madr);
        mem->setBCR<4>((blocks << 16) | bs);
        mem->dmaInterruptError();
        scheduleSPUDMAIRQ(1);
        return true;
    };

    if (chcr & 0x10000000) {
        mem->setCHCR<4>(chcr & ~0x10000000);
        if (blocks && bs && !block(spuRequests(chcr))) return stop();
    }
    while (blocks && bs) {
        if (!spuRequests(chcr)) {
            mem->setMADR<4>(madr);
            mem->setBCR<4>((blocks << 16) | bs);
            spu->setDMAWaiting(true);
            return true;
        }
        if (!block(true)) return stop();
    }
    mem->setMADR<4>(madr);
    mem->setBCR<4>(bs);
    const uint32_t cycles = toSpu ? spuWriteDMACycles(moved) : moved * bs / 2;
    scheduleSPUDMAIRQ(cycles ? cycles : 1);
    if (toSpu) spu->writeDMAEndsAt(PCSX::g_emulator->m_cpu->m_regs.cycle + cycles);
    return true;
}

void dmaBusyCleared(unsigned n) {
    if (n <= 1) PCSX::g_emulator->m_mdec->dmaStopped(n);
    if (n == 2) {
        PCSX::g_emulator->m_cpu->unschedule(PCSX::Schedule::GPUDMA);
        PCSX::g_emulator->m_gpu->dmaStopped();
    }
    if (n == 4) {
        // A transfer that software stops does not complete later: drop its pending completion so it
        // cannot end the next transfer on this channel.
        PCSX::g_emulator->m_cpu->unschedule(PCSX::Schedule::SPUDMA);
        PCSX::g_emulator->m_spu->setDMAWaiting(false);
    }
}

void dma4Resume() {
    auto &mem = PCSX::g_emulator->m_mem;
    auto &spu = PCSX::g_emulator->m_spu;
    if (!spu->getDMAWaiting()) return;
    const uint32_t chcr = mem->getCHCR<4>();
    if (!(chcr & 0x01000000)) {
        spu->setDMAWaiting(false);
        return;
    }
    // A busy channel that DPCR has disabled keeps waiting.
    if (!mem->isDMAEnabled<4>() || !spuRequests(chcr)) return;
    dma4Sync1(chcr);
}

bool dma4(uint32_t madr, uint32_t bcr, uint32_t chcr) {  // SPU
    // A CHCR write that keeps bit 24 while the channel waits between blocks does not start a new
    // transfer: the remaining blocks take its direction and step when the transfer mode asks.
    if (PCSX::g_emulator->m_spu->getDMAWaiting()) return true;
    // A new transfer: whatever completion an earlier one scheduled is not its own.
    PCSX::g_emulator->m_cpu->unschedule(PCSX::Schedule::SPUDMA);
    // Sync 1 that is forced (bit 28), steps backwards (bit 1), or that the SPU is not asking for yet.
    if ((chcr & 0x00000600) == 0x00000200 && ((chcr & 0x10000002) || !spuRequests(chcr))) {
        return dma4Sync1(chcr);
    }
    auto &mem = PCSX::g_emulator->m_mem;
    auto &spu = PCSX::g_emulator->m_spu;
    const bool debug = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                           .get<PCSX::Emulator::DebugSettings::Debug>();
    const uint32_t words = (bcr >> 16) * (bcr & 0xffff);
    const uint64_t bytes = uint64_t(words) * 4;

    switch (chcr) {
        case 0x01000201:  // cpu to spu transfer
            if (!mem->getPointer<uint16_t>(madr)) break;
            // Sampled before the transfer, which is what advances it. madr rides along in the
            // value field so an upload can be traced back to where in main RAM it came from.
            PCSX::g_emulator->m_spuLogger->log(PCSX::SPULogger::Kind::DMAWrite, spu->getTransferAddr(), bytes, madr);
            mem->forEachDMARun(madr, words, [&spu](uint32_t *p, uint32_t, uint32_t run) {
                spu->writeDMAMem(reinterpret_cast<uint16_t *>(p), run * 2);
            });
            if (debug) PCSX::g_emulator->m_debug->checkDMA(4, madr, bytes, false);

            {
                const uint32_t cycles = spuWriteDMACycles(bcr >> 16);
                scheduleSPUDMAIRQ(cycles);
                spu->writeDMAEndsAt(PCSX::g_emulator->m_cpu->m_regs.cycle + cycles);
            }
            return false;

        case 0x01000200:  // spu to cpu transfer
            if (!mem->getPointer<uint16_t>(madr)) break;
            PCSX::g_emulator->m_spuLogger->log(PCSX::SPULogger::Kind::DMARead, spu->getTransferAddr(), bytes, madr);
            mem->forEachDMARun(madr, words, [&spu](uint32_t *p, uint32_t addr, uint32_t run) {
                spu->readDMAMem(reinterpret_cast<uint16_t *>(p), run * 2);
                PCSX::g_emulator->m_cpu->Clear(addr, run);
            });
            mem->msanDmaWrite(madr, bytes);
            if (debug) PCSX::g_emulator->m_debug->checkDMA(4, madr, bytes, true);

#if 1
            scheduleSPUDMAIRQ((bcr >> 16) * (bcr & 0xffff) / 2);
#else
            // Experimental burst dma transfer (0.333x max)
            scheduleSPUDMAIRQ((bcr >> 16) * (bcr & 0xffff) / 3);
#endif
            return false;

        default:
            break;
    }

    spuInterrupt();
    return false;
}

void dma6(uint32_t madr, uint32_t bcr, uint32_t chcr) {
    auto &mem = PCSX::g_emulator->m_mem;

    // The OTC never raises a DMA request, so bit 28 (start/trigger) is required: with bit 24 alone the
    // channel stays busy until software clears bit 24.
    if ((chcr & 0x11000000) == 0x11000000) {
        if (!mem->dmaReaches(madr) || !mem->getPointer<uint32_t>(madr)) {
            if (!mem->dmaReaches(madr)) mem->dmaInterruptError();
            gpuotcInterrupt();
            return;
        }

        // BCR = 0 asks for 10000h words.
        const uint32_t size = bcr ? bcr : 0x10000;
        uint32_t written = 0;

        // Going down past address 0 leaves the window: the links from there on are not written, and
        // neither is the terminator.
        while ((written < size) && mem->dmaReaches(madr)) {
            const bool last = ++written == size;
            if (mem->msanInitialized() && PCSX::Memory::inMsanRange(madr)) {
                // use write32 instead of the direct pointer so that the msan memory gets marked as usable
                mem->write32(madr, last ? 0xffffff : PCSX::Memory::c_msanChainMarker);
                if (!last) mem->msanSetChainPtr(madr, madr - 4, 0);
            } else if (auto *p = mem->getPointer<uint32_t>(madr)) {
                *p = SWAP_LE32(last ? 0xffffff : (madr - 4) & 0xffffff);
            }
            madr -= 4;
        }
        madr += 4;
        if (written != size) mem->dmaInterruptError();
        mem->msanDmaWrite(madr, uint64_t(written) * 4);
        if (PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                .get<PCSX::Emulator::DebugSettings::Debug>()) {
            PCSX::g_emulator->m_debug->checkDMA(6, madr, uint64_t(written) * 4, true);
        }

#if 1
        scheduleGPUOTCDMAIRQ(size);
#else
        // Experimental burst dma transfer (0.333x max)
        scheduleGPUOTCDMAIRQ(size / 3);
#endif
    }
}

void gpuotcInterrupt() {
    auto &mem = PCSX::g_emulator->m_mem;
    // Bits 24 and 28 both clear on completion.
    mem->setCHCR<6>(mem->getCHCR<6>() & ~0x11000000);
    mem->dmaInterrupt<6>();
}
