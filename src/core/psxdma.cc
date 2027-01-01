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

// The SPU's FIFO: of a larger block the rest does not reach sound RAM, or reads as the last halfword
// over and over (SCPH-1001, 5501, 7001).
static constexpr uint32_t c_spuFifoWords = 16;

// The SPU asks for a sync-1 DMA4 block while SPUCNT's transfer mode is DMA write (2) for a
// transfer into sound RAM, or DMA read (3) for one out of it. It asks for none while it is off.
static bool spuRequests(uint32_t chcr) {
    const uint16_t ctrl = PCSX::g_emulator->m_spu->getCtrl();
    if (!(ctrl & 0x8000)) return false;
    const unsigned mode = (ctrl >> 4) & 3;
    return (chcr & 1) ? mode == 2 : mode == 3;
}

// MSAN addresses stay as they are, anything else has 24 bits.
static uint32_t dmaAddress(uint32_t addr) {
    auto &mem = PCSX::g_emulator->m_mem;
    return (mem->msanInitialized() && PCSX::Memory::inMsanRange(addr)) ? (addr & 0xfffffffc) : (addr & 0xfffffc);
}
static uint32_t dmaStep(uint32_t chcr) { return (chcr & 2) ? uint32_t(-4) : 4u; }

// DMA reads need 1F801014h bits 24-27 at 2 or more, which libspu sets. With the 0 the BIOS leaves there, the
// strobe is too short: a block starts with FFFFh, everything else comes one halfword late, and the last one is
// lost (SCPH-1001, 5501, 7001). The FFFFh a console puts in the middle now and then is left out.
static bool spuReadsLate() {
    return (PCSX::g_emulator->m_mem->readHardwareRegister<0x1014>() & 0x2f000000) == 0x20000000;
}

// Moves `words` words at madr between RAM and the FIFO. False if they run out of the window.
static bool dma4Block(uint32_t chcr, uint32_t madr, uint32_t words) {
    auto &mem = PCSX::g_emulator->m_mem;
    auto &spu = PCSX::g_emulator->m_spu;
    const uint32_t step = dmaStep(chcr);
    const bool toSpu = chcr & 1;
    PCSX::g_emulator->m_spuLogger->log(toSpu ? PCSX::SPULogger::Kind::DMAWrite : PCSX::SPULogger::Kind::DMARead,
                                       spu->getTransferAddr(), words * 4, madr);
    uint32_t i = 0;
    uint16_t last = 0;
    const bool late = !toSpu && spuReadsLate();
    uint16_t before = 0xffff;
    uint16_t fifo[c_spuFifoWords * 2];
    uint32_t filled = 0;
    for (; i < words; i++) {
        const uint32_t addr = madr + i * step;
        if (!mem->dmaReaches(addr)) break;
        uint16_t *p = mem->getPointer<uint16_t>(addr);
        if (!p) continue;
        if (toSpu) {
            if (i < c_spuFifoWords) {
                fifo[filled++] = p[0];
                fifo[filled++] = p[1];
            }
        } else {
            if (i < c_spuFifoWords) {
                spu->readDMAMem(p, 2);
                last = p[1];
            } else {
                p[0] = p[1] = last;
            }
            if (late) {
                const uint16_t next = p[1];
                p[1] = p[0];
                p[0] = before;
                before = next;
            }
            mem->msanDmaWrite(addr, 4);
            PCSX::g_emulator->m_cpu->Clear(addr, 1);
        }
    }
    if (filled) spu->writeDMAMem(fifo, filled);
    if (i && PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                 .get<PCSX::Emulator::DebugSettings::Debug>()) {
        // One that steps down covers its words ending at madr.
        const uint32_t low = (chcr & 2) ? madr - (i - 1) * 4 : madr;
        PCSX::g_emulator->m_debug->checkDMA(4, low, i * 4, !toSpu);
    }
    return i == words;
}

// A block that the SPU did not ask for goes nowhere, and one from it reads as FFFFh (SCPH-1001, 5501, 7001).
static void dma4Nothing(uint32_t chcr, uint32_t madr, uint32_t words) {
    if (chcr & 1) return;
    auto &mem = PCSX::g_emulator->m_mem;
    for (uint32_t i = 0; i < words; i++) {
        const uint32_t addr = madr + i * dmaStep(chcr);
        if (!mem->dmaReaches(addr)) break;
        uint32_t *p = mem->getPointer<uint32_t>(addr);
        if (!p) continue;
        *p = 0xffffffff;
        mem->msanDmaWrite(addr, 4);
        PCSX::g_emulator->m_cpu->Clear(addr, 1);
    }
}

static bool dma4Stop() {
    PCSX::g_emulator->m_mem->dmaInterruptError();
    scheduleSPUDMAIRQ(1);
    return true;
}

// Sync 0 is a single block. It waits for the SPU to ask, too, unless it is forced (CHCR bit 28). MADR and BCR
// stay as they were, except with chopping (SCPH-1001, 5501, 7001).
static bool dma4Sync0(uint32_t chcr) {
    auto &mem = PCSX::g_emulator->m_mem;
    auto &spu = PCSX::g_emulator->m_spu;
    const bool forced = chcr & 0x10000000;
    const bool requested = spuRequests(chcr);
    spu->setDMAWaiting(!forced && !requested);
    if (!forced && !requested) return true;
    mem->setCHCR<4>(chcr & ~0x10000000);
    const uint32_t madr = dmaAddress(mem->getMADR<4>());
    const uint32_t bcr = mem->getBCR<4>();
    const uint32_t words = (bcr & 0xffff) ? (bcr & 0xffff) : 0x10000;
    if (!requested) {
        dma4Nothing(chcr, madr, words);
    } else if (!dma4Block(chcr, madr, words)) {
        return dma4Stop();
    }
    if (chcr & 0x100) {
        mem->setMADR<4>(madr + words * dmaStep(chcr));
        mem->setBCR<4>(bcr & 0xffff0000);
    }
    // One that is not forced has to wait for the transfer before it.
    const uint32_t cycles = requested ? spu->dmaStarted(1, words, chcr & 1) : 0;
    scheduleSPUDMAIRQ(forced ? words * ((chcr & 1) ? 17 : 33) / 4 + 16 : cycles);
    return true;
}

// Moves the blocks left in BCR from MADR one at a time, re-reading direction and step from CHCR, so
// MADR and BCR rewritten while the channel waited between blocks take effect. A forced block (CHCR
// bit 28) taken while the transfer mode does not ask for it is read from RAM, MADR moves past it,
// and none of it reaches sound RAM (SCPH-1000, 5501, 7001).
static bool dma4Sync1(uint32_t chcr) {
    auto &mem = PCSX::g_emulator->m_mem;
    auto &spu = PCSX::g_emulator->m_spu;
    uint32_t madr = dmaAddress(mem->getMADR<4>());
    const uint32_t bcr = mem->getBCR<4>();
    const uint32_t bs = bcr & 0xffff;
    uint32_t blocks = bcr >> 16;
    uint32_t moved = 0;   // out of or into RAM
    uint32_t landed = 0;  // and into or out of sound RAM
    spu->setDMAWaiting(false);

    // Returns false if the block runs out of the window, which stops the channel at that block.
    auto block = [&](bool lands) {
        if (!lands) {
            dma4Nothing(chcr, madr, bs);
        } else if (!dma4Block(chcr, madr, bs)) {
            return false;
        }
        madr += bs * dmaStep(chcr);
        blocks--;
        moved++;
        if (lands) landed++;
        return true;
    };
    auto stop = [&]() {
        mem->setMADR<4>(madr);
        mem->setBCR<4>((blocks << 16) | bs);
        return dma4Stop();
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
    const uint32_t cycles = landed ? spu->dmaStarted(landed, bs, chcr & 1) : 0;
    scheduleSPUDMAIRQ(cycles + (moved - landed) * (150 + bs) + 1);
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
    switch (chcr & 0x700) {
        case 0x000:
        case 0x100:
            dma4Sync0(chcr);
            break;
        case 0x200:
            dma4Sync1(chcr);
            break;
    }
}

bool dma4(uint32_t madr, uint32_t bcr, uint32_t chcr) {  // SPU
    // A CHCR write that keeps bit 24 while the channel waits between blocks does not start a new
    // transfer: the remaining blocks take its direction and step when the transfer mode asks.
    // Bit 28 forces the next one through even so (SCPH-1001, 5501, 7001).
    if (PCSX::g_emulator->m_spu->getDMAWaiting() && !(chcr & 0x10000000)) return true;
    // A new transfer: whatever completion an earlier one scheduled is not its own.
    PCSX::g_emulator->m_cpu->unschedule(PCSX::Schedule::SPUDMA);
    if ((chcr & 0x00000600) == 0) return dma4Sync0(chcr);
    // Blocks and chopping together never finish. SCPH-1001 and 5501 lock up, 7001 goes on without it.
    if ((chcr & 0x00000700) == 0x00000300) return true;
    // Sync 1 with any other bit set, as forced (28) or backwards (1), that the SPU is not asking for yet, with
    // blocks its FIFO has no room for, or that reads with too short a strobe.
    if ((chcr & 0x00000600) == 0x00000200 && ((chcr & ~1u) != 0x01000200 || !spuRequests(chcr) ||
                                              (bcr & 0xffff) > c_spuFifoWords || (!(chcr & 1) && spuReadsLate()))) {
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

            scheduleSPUDMAIRQ(spu->dmaStarted(bcr >> 16, bcr & 0xffff, true));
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

            scheduleSPUDMAIRQ(spu->dmaStarted(bcr >> 16, bcr & 0xffff, false));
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
        PCSX::g_emulator->m_cpu->startDMA(size + size / 16);  // all of it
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
