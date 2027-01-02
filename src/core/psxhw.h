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

#pragma once

#include "core/hwevents.h"
#include "core/psxcounters.h"
#include "core/psxdma.h"
#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"

namespace PCSX {

class HW {
  public:
    void reset();
    uint8_t read8(uint32_t add);
    uint16_t read16(uint32_t add);
    uint32_t read32(uint32_t add);
    void write8(uint32_t add, uint32_t value);
    void write16(uint32_t add, uint32_t value);
    void write32(uint32_t add, uint32_t value);
    // How much of the word on the bus the register at an address takes from a store narrower than that.
    enum class StoreWidth { Bytes, Halfword, Word };
    static StoreWidth storeWidth(uint32_t address);
    // Where it matters which bytes of a word LWL, LWR, SWL and SWR want: the CD-ROM and the SPU get an access in
    // pieces, and the data register of a serial port gives four bytes only to a load of the whole word. The mask has
    // the wanted bytes of the word at `address`, and the value has them in their place.
    static bool seesByteCount(uint32_t address);
    uint32_t readBytes(uint32_t address, uint32_t byteMask);
    void writeBytes(uint32_t address, uint32_t value, uint32_t byteMask);
    // Two bits of the delay/size registers.
    static constexpr uint32_t c_busIs16Bits = 0x1000;
    static constexpr uint32_t c_busAutoIncrement = 0x2000;
    // The channel had the bus, for 1F8010F8h.
    void dmaServed(unsigned channel);

  private:
    // The CHCR bits that DMA0 to DMA5 keep (SCPH-1001, 5501, 7001).
    static constexpr uint32_t c_chcrMask = 0x71770703;
    uint32_t readGPUPort(uint32_t hwadd);
    void writeSerial(uint32_t hwadd, uint32_t bus);
    uint32_t readDMAArbitration();
    uint32_t readCDRom(uint32_t add, unsigned size);
    void writeCDRom(uint32_t add, uint32_t value, unsigned size);
    static uint32_t spuBus();
    uint32_t readSPU(uint32_t add, unsigned size);
    void writeSPU(uint32_t add, uint32_t value, unsigned size);
    void writeDPCR(uint32_t value);
    void dma0(uint32_t madr, uint32_t bcr, uint32_t chcr);
    bool dma0Waits() const;
    bool dma1(uint32_t madr, uint32_t bcr, uint32_t chcr);
    bool dma2(uint32_t madr, uint32_t bcr, uint32_t chcr);
    void dma3(uint32_t madr, uint32_t bcr, uint32_t chcr);

    template <unsigned n>
    void dmaExec(uint32_t chcr) {
        auto& mem = g_emulator->m_mem;
        uint32_t written = chcr;
        const uint32_t oldMode = mem->template getCHCR<n>() & 0x01000600;
        const bool wasBusy = oldMode & 0x01000000;
        // On a console a DMA3 burst that isn't chopped is over before the CPU gets to write here again. The CPU goes on
        // during the burst in the emulator, so its end can still be ahead.
        if constexpr (n == 3) {
            if (g_emulator->m_cpu->isScheduled(Schedule::CDRDMA)) {
                g_emulator->m_cpu->unschedule(Schedule::CDRDMA);
                if ((mem->template getCHCR<3>() & 0x01000100) == 0x01000000) mem->template dmaInterrupt<3>();
            }
        }
        if constexpr (n == 6) {
            // Only bits 24, 28 and 30 of DMA6 CHCR are writable; bit 1 (step backwards) always reads 1.
            chcr = (chcr & 0x51000000) | 0x00000002;
        } else {
            chcr &= c_chcrMask;
        }
        mem->setCHCR<n>(chcr);
        if (!(chcr & 0x01000000)) dmaBusyCleared(n);
        // The words are moved at once here, and the channel stays busy until its event, or a DMA0 until the MDEC has
        // taken them all. BCR has counted down to 0 by then, which isn't the 10000h blocks it would be for a new
        // transfer.
        if constexpr (n <= 2) {
            constexpr Schedule c_events[] = {Schedule::MDECINDMA, Schedule::MDECOUTDMA, Schedule::GPUDMA};
            if (wasBusy && ((chcr & 0x01000600) == 0x01000200) && ((mem->template getBCR<n>() >> 16) == 0) &&
                (g_emulator->m_cpu->isScheduled(c_events[n]) || ((n == 0) && dma0Waits()))) {
                mem->setCHCR<n>(chcr & ~0x10000000);
                return;
            }
        }
        // The same for a DMA2 burst that has begun, and for a list whose end marker MADR already holds.
        if constexpr (n == 2) {
            const uint32_t mode = chcr & 0x01000600;
            const bool ended = (mode == 0x01000400) && ((mem->getMADR<2>() & 0xff800000) == 0x00800000);
            if ((oldMode == mode) && ((mode == 0x01000000) || ended) &&
                g_emulator->m_cpu->isScheduled(Schedule::GPUDMA)) {
                mem->setCHCR<n>(chcr & ~0x10000000);
                return;
            }
        }
        if ((chcr & 0x01000000) && mem->template isDMAEnabled<n>()) {
            uint32_t madr = mem->template getMADR<n>();
            auto& events = *g_emulator->m_hwEvents;
            if (events.armed(HWEvents::Source::DMA)) [[unlikely]] {
                events.record(HWEvents::DMAStart, n, madr, mem->template getBCR<n>(), written);
            }
            // The others can wait for their device first, and count when they move something.
            if constexpr (n == 3) dmaServed(n);
            if constexpr (n == 6) {
                if (chcr & 0x10000000) dmaServed(n);
            }
            uint32_t mode = (chcr & 0x00000600) >> 9;
            bool usingMsan = g_emulator->m_mem->msanInitialized();
            // DMA2 blocks and DMA6 see bit 23 of the address, and stop on it (nugget tests/dma/edges). A DMA2
            // burst reads MADR by itself.
            const uint32_t mask = ((n == 6) || ((n == 2) && (mode == 1))) ? 0xfffffc : 0x7ffffc;
            if (usingMsan && PCSX::Memory::inMsanRange(madr)) {
                madr &= 0xfffffffc;
            } else {
                madr &= mask;
            }
            uint32_t bcr = mem->template getBCR<n>();
            // A block size of 0 is 10000h words; only DMA0 and DMA2 move them here, the others move nothing.
            const uint32_t blockSize = ((n == 0) || (n == 2)) ? Memory::dmaCount(bcr & 0xffff) : (bcr & 0xffff);
            if constexpr (n == 0) {
                dma0(madr, bcr, chcr);
            } else if constexpr (n == 1) {
                // It sets MADR and BCR as its words go out, which may be later.
                if (dma1(madr, bcr, chcr)) return;
            } else if constexpr (n == 2) {
                if (dma2(madr, bcr, chcr)) return;
            } else if constexpr (n == 3) {
                dma3(madr, bcr, chcr);
            } else if constexpr (n == 4) {
                if (dma4(madr, bcr, chcr)) return;
            } else if constexpr (n == 6) {
                // The OTC leaves MADR and BCR as they were written.
                dma6(madr, bcr, chcr);
                return;
            }
            if (mode == 2) {
                uint32_t usedAddr[3] = {0xffffff, 0xffffff, 0xffffff};
                uint32_t DMACommandCounter = 0;

                do {
                    if (usingMsan && PCSX::Memory::inMsanRange(madr)) {
                        madr &= 0xfffffffc;
                        switch (g_emulator->m_mem->msanGetStatus<4>(madr)) {
                            case PCSX::MsanStatus::UNINITIALIZED:
                                g_system->log(LogClass::GPU,
                                              _("GPU DMA went into usable but uninitialized msan memory: %8.8lx\n"),
                                              madr);
                                g_system->pause();
                                return;
                            case PCSX::MsanStatus::UNUSABLE:
                                g_system->log(LogClass::GPU, _("GPU DMA went into unusable msan memory: %8.8lx\n"),
                                              madr);
                                g_system->pause();
                                return;
                            case PCSX::MsanStatus::OK:
                                break;
                        }
                    } else {
                        madr &= 0x7ffffc;
                    }

                    if (DMACommandCounter++ > 2000000) break;
                    if (madr == usedAddr[1]) break;
                    if (madr == usedAddr[2]) break;

                    if (madr < usedAddr[0]) {
                        usedAddr[1] = madr;
                    } else {
                        usedAddr[2] = madr;
                    }

                    usedAddr[0] = madr;
                    const uint32_t* header = mem->getPointer<uint32_t>(madr);
                    if (!header) break;
                    uint32_t nextMadr = SWAP_LEu32(*header) & 0xffffff;
                    if (usingMsan && nextMadr == Memory::c_msanChainMarker) {
                        madr = g_emulator->m_mem->msanGetChainPtr(madr);
                        continue;
                    }
                    madr = nextMadr;
                } while (!(madr & 0x800000));
                // Only a node address past RAM other than the FFFFFFh terminator is a bus error. A list
                // that loops forever, which the walk above gives up on, raises none on hardware
                // (gpu/dma-loop/loopRaisesNoDmaError, SCPH-1000 and SCPH-1001).
                if ((madr & 0x800000) && ((madr & 0xffffff) != 0xffffff)) {
                    mem->dmaInterruptError();
                }
            } else {
                uint32_t size = Memory::dmaCount(bcr >> 16) * blockSize;
                madr = madr + size * 4;
            }
            if constexpr ((n == 0) || (n == 1) || (n == 2) || (n == 4)) {
                // A block that leaves the window stops the channel: MADR and BCR stay at that block.
                const uint32_t start = mem->template getMADR<n>() & mask;
                const uint64_t blockBytes = uint64_t(blockSize) * 4;
                const uint32_t blocks = Memory::dmaCount(bcr >> 16);
                const bool inMsan = usingMsan && PCSX::Memory::inMsanRange(mem->template getMADR<n>());
                if ((mode == 1) && !inMsan && (start + blockBytes * blocks > Memory::c_dmaWindow)) {
                    const uint32_t moved = start < Memory::c_dmaWindow ? (Memory::c_dmaWindow - start) / blockBytes : 0;
                    mem->template setMADR<n>(start + moved * blockBytes);
                    mem->template setBCR<n>(((blocks - moved) << 16) | (bcr & 0xffff));
                    mem->dmaInterruptError();
                    return;
                }
            }
            mem->template setMADR<n>(madr);
            if (mode == 0) {
                mem->template setBCR<n>(bcr & 0xffff0000);
            } else if (mode == 1) {
                mem->template setBCR<n>(bcr & 0x0000ffff);
            }
        }
    }
};

}  // namespace PCSX
