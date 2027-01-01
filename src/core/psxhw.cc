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

#include "core/psxhw.h"

#include <stdint.h>
#include <string.h>

#include <bit>

#include "core/alloc-tracker.h"
#include "core/cdrom.h"
#include "core/debug.h"
#include "core/gpu.h"
#include "core/guest-command.h"
#include "core/hwevents.h"
#include "core/logger.h"
#include "core/mdec.h"
#include "core/pio-cart.h"
#include "core/psxemulator.h"
#include "core/sio.h"
#include "core/sio1.h"
#include "lua/luawrapper.h"
#include "spu/interface.h"
#include "supportpsx/memory.h"

/* Addresses that answer a load without a bus error but have nothing behind them, and read all ones on
   SCPH-1001, SCPH-5501, SCPH-7001 and SCPH-9002: the SPU area past its registers, and the EXP2 window
   below the emulator's own registers at 1F802080h. */
static constexpr bool readsAllOnes(uint32_t hwadd) {
    return ((hwadd >= 0x1f801e80) && (hwadd < 0x1f802000)) || ((hwadd >= 0x1f802000) && (hwadd < 0x1f802080));
}

static constexpr bool isGPUPort(uint32_t hwadd) { return (hwadd & ~7) == 0x1f801810; }
static constexpr bool isCDRomPort(uint32_t hwadd) { return (hwadd & ~3) == 0x1f801800; }
static constexpr bool isWritableSPURegister(uint32_t hwadd) { return (hwadd >= 0x1f801c00) && (hwadd < 0x1f801e00); }
// The SPU's registers, and the current volumes of its voices from 1F801E00h.
static constexpr bool isSPURegister(uint32_t hwadd) { return (hwadd >= 0x1f801c00) && (hwadd < 0x1f801e60); }

void PCSX::HW::reset() {
    if (g_emulator->settings.get<Emulator::SettingSpuIrq>()) g_emulator->m_mem->setIRQ(0x200);

    memset(g_emulator->m_mem->m_hard, 0, 0x10000);
    // RAM_SIZE is now 0 again, and the RAM window has to follow it.
    g_emulator->m_mem->setLuts();

    g_emulator->m_mdec->init();
    g_emulator->m_cdrom->reset();
    g_emulator->m_counters->init();
    g_emulator->m_spu->resetCaptureBuffer();
}

// The GPU has a 32-bit port and no byte lanes. A byte or halfword load reads the whole register, taking a
// word out of a VRAM transfer, and keeps the part at its address.
uint32_t PCSX::HW::readGPUPort(uint32_t hwadd) { return read32(hwadd & ~3) >> ((hwadd & 3) * 8); }

// The mode, control and baud rate registers of the two serial ports.
static constexpr bool isSerialRegister(uint32_t hwadd) { return (hwadd & ~0x17) == 0x1f801048; }
static constexpr bool isSerialData(uint32_t hwadd) { return (hwadd & ~0x13) == 0x1f801040; }
static constexpr bool isSerialStatus(uint32_t hwadd) { return (hwadd & ~0x13) == 0x1f801044; }

static uint32_t readSerialData(uint32_t hwadd, bool wholeWord) {
    using namespace PCSX;
    return (hwadd & 0x10) ? g_emulator->m_sio1->readData(wholeWord) : g_emulator->m_sio->readData(wholeWord);
}

// The fourth word of each timer has nothing in it.
static constexpr bool isTimer(uint32_t hwadd) {
    return (hwadd >= 0x1f801100) && (hwadd < 0x1f801130) && ((hwadd & 0xc) != 0xc);
}
// The timers, the status of the MDEC and 1F8010F8h are worked out at each load, and any load of a timer's mode clears
// its flags, whatever part of the word it takes.
static constexpr bool readsAsWord(uint32_t hwadd) {
    return isTimer(hwadd) || ((hwadd & ~3) == 0x1f801824) || ((hwadd & ~3) == 0x1f8010f8);
}

static constexpr bool isDMAChannel(uint32_t hwadd) { return (hwadd >= 0x1f801080) && (hwadd < 0x1f8010f0); }
// Each DMA channel has its CHCR a second time after it.
static constexpr uint32_t unmirrorCHCR(uint32_t hwadd) {
    return isDMAChannel(hwadd) && ((hwadd & 0xc) == 0xc) ? hwadd - 4 : hwadd;
}

// A store puts the whole CPU register on the bus, shifted up to its address, whatever its width. The registers inside
// the CPU and the GPU ports take all 32 bits of that. The BCR of the DMA channels are the exception. Measured on
// SCPH-1000, 5501, 7001 and 9002 (nugget tests/bus/partial-writes and tests/bus/ondie-write-width). SIO0 sends the
// lowest byte of it at every store, which is 0 at an odd address (tests/sio/sio0-data).
static constexpr bool takesWholeWord(uint32_t hwadd) {
    const uint32_t word = hwadd & ~3;
    if (isDMAChannel(word)) return (word & 0xc) != 4;
    return ((word >= 0x1f801000) && (word < 0x1f801024)) || (word == 0x1f801040) || (word == 0x1f801060) ||
           ((word & ~4) == 0x1f801070) || ((word >= 0x1f8010f0) && (word < 0x1f801130)) || isGPUPort(word) ||
           ((word & ~4) == 0x1f801820);
}

// The serial ports and the SPU take the halfword at the address.
static constexpr bool takesHalfword(uint32_t hwadd) {
    return isSerialRegister(hwadd) || isSerialStatus(hwadd) || isWritableSPURegister(hwadd);
}

PCSX::HW::StoreWidth PCSX::HW::storeWidth(uint32_t address) {
    const uint32_t segment = address >> 29;
    if ((segment != 0) && (segment != 4) && (segment != 5)) return StoreWidth::Bytes;
    const uint32_t hwadd = address & 0x1fffffff;
    if (takesWholeWord(hwadd)) return StoreWidth::Word;
    return takesHalfword(hwadd) ? StoreWidth::Halfword : StoreWidth::Bytes;
}

// `bus` is the CPU register shifted up to its place in the word. A word store only reaches the lower register.
void PCSX::HW::writeSerial(uint32_t hwadd, uint32_t bus) {
    const uint16_t value = (hwadd & 2) ? bus >> 16 : bus;
    hwadd &= ~1;
    // Nothing is there, it reads as 0.
    if (hwadd == 0x1f80104c) return;
    // For the debugger, which doesn't read the ports.
    uint16_t* ptr = (uint16_t*)&g_emulator->m_mem->m_hard[hwadd & 0xffff];
    *ptr = SWAP_LEu16(value);
    switch (hwadd) {
        case 0x1f801048:
            g_emulator->m_sio->writeMode16(value);
            break;
        case 0x1f80104a:
            g_emulator->m_sio->writeCtrl16(value);
            break;
        case 0x1f80104e:
            g_emulator->m_sio->writeBaud16(value);
            break;
        case 0x1f801058:
            g_emulator->m_sio1->writeMode16(value);
            break;
        case 0x1f80105a:
            g_emulator->m_sio1->writeCtrl16(value);
            break;
        case 0x1f80105c:
            g_emulator->m_sio1->writeGuizmo(value);
            break;
        case 0x1f80105e:
            g_emulator->m_sio1->writeBaud16(value);
            break;
    }
}

// The bits that exist in the memory control registers. The two base addresses always have 1Fh on top.
static constexpr uint32_t memctrlBits(uint32_t hwadd, uint32_t value) {
    if (hwadd <= 0x1f801004) return (value & 0x00ffffff) | 0x1f000000;
    if (hwadd == 0x1f801008) return value & 0xaf1fffff;
    return value & (hwadd == 0x1f801020 ? 0x0003ffff : 0x2f1fffff);
}

// 1F8010F8h: how long ago each DMA channel was served, 3 bits each, and above it who is ahead of whom. A lower number
// in DPCR is ahead, and the one served longer ago when they are the same. Number 7 is the CPU.
static constexpr uint32_t c_dmaRanksAtReset = 0x00fac688;

static uint32_t dmaRanks() {
    const uint32_t ranks = PCSX::g_emulator->m_mem->readHardwareRegister<0x10f8>() & 0x00ffffff;
    // Older save states have 0 there, or what the guest wrote.
    uint32_t seen = 0;
    for (unsigned i = 0; i < 8; i++) seen |= 1 << ((ranks >> (i * 3)) & 7);
    return seen == 0xff ? ranks : c_dmaRanksAtReset;
}

void PCSX::HW::dmaServed(unsigned channel) {
    const uint32_t ranks = dmaRanks();
    const uint32_t old = (ranks >> (channel * 3)) & 7;
    uint32_t updated = 0;
    for (unsigned i = 0; i < 8; i++) {
        const uint32_t rank = (ranks >> (i * 3)) & 7;
        updated |= (i == channel ? 0 : rank < old ? rank + 1 : rank) << (i * 3);
    }
    g_emulator->m_mem->writeHardwareRegister<0x10f8>(updated);
}

uint32_t PCSX::HW::readDMAArbitration() {
    const uint32_t ranks = dmaRanks();
    const uint32_t dpcr = g_emulator->m_mem->readHardwareRegister<0x10f0>();
    const auto ahead = [&](unsigned a, unsigned b) {
        const uint32_t numberA = (dpcr >> (a * 4)) & 7, numberB = (dpcr >> (b * 4)) & 7;
        if (numberA != numberB) return numberB < numberA;
        return ((ranks >> (b * 3)) & 7) > ((ranks >> (a * 3)) & 7);
    };
    uint32_t value = ranks;
    const auto match = [&](unsigned bit, unsigned a, unsigned b) {
        const bool second = ahead(a, b);
        if (second) value |= 1 << bit;
        return second ? b : a;
    };
    const unsigned high = match(25, match(26, 4, 5), match(24, 6, 7));
    const unsigned low = match(29, match(30, 0, 1), match(28, 2, 3));
    match(27, low, high);
    return value;
}

namespace {

void recordSPUWrite(uint32_t hwadd, uint16_t value, uint32_t width) {
    auto& events = *PCSX::g_emulator->m_hwEvents;
    if (!events.armed(PCSX::HWEvents::Source::SPU)) [[likely]]
        return;
    events.record(PCSX::HWEvents::SPURegWrite, hwadd, value, width);
    // The SPU decodes KON and KOFF on even addresses only, so a byte write to an
    // odd one keys nothing.
    if (hwadd & 1) return;
    // The upper halves of KON and KOFF hold voices 16 to 23 in their low byte.
    const uint32_t voices = (uint32_t(value) << ((hwadd & 2) ? 16 : 0)) & 0xffffff;
    switch (hwadd & ~3u) {
        case 0x1f801d88:
            events.record(PCSX::HWEvents::SPUKeyOn, voices);
            break;
        case 0x1f801d8c:
            events.record(PCSX::HWEvents::SPUKeyOff, voices);
            break;
    }
}

}  // namespace

// A device on the external bus gets a load or a store in pieces. Bit 12 of its delay/size register tells how wide it
// is: clear, one piece for each byte; set, one for each halfword, and only one for the three bytes of an LWL, LWR, SWL
// or SWR. Bit 13 makes the address go up from piece to piece. Without it they all go to the first address. Measured on
// SCPH-1000, 1001, 5501, 7001, 7501 and 9002 (nugget tests/bus/bus-width).
// Here `add` is the first byte of the access, and that byte is the lowest one of the value.

static constexpr unsigned pieces(unsigned size) { return size == 4 ? 2 : 1; }

// The CD-ROM controller has 8 data lines, and the upper half of a 16-bit bus reads as ones.
uint32_t PCSX::HW::readCDRom(uint32_t add, unsigned size) {
    const uint32_t setup = g_emulator->m_mem->readHardwareRegister<0x1018>();
    const unsigned step = (setup & c_busAutoIncrement) ? 1 : 0;
    const auto port = [](uint32_t address) -> uint32_t {
        switch (address & 3) {
            case 0:
                return g_emulator->m_cdrom->read0();
            case 1:
                return g_emulator->m_cdrom->read1();
            case 2:
                return g_emulator->m_cdrom->read2();
            default:
                return g_emulator->m_cdrom->read3();
        }
    };
    uint32_t value = 0;
    if (setup & c_busIs16Bits) {
        for (unsigned i = 0; i < pieces(size); i++) value |= (port(add + i * 2 * step) | 0xff00) << (i * 16);
        return value >> ((add & 1) * 8);
    }
    for (unsigned i = 0; i < size; i++) value |= port(add + i * step) << (i * 8);
    return value;
}

void PCSX::HW::writeCDRom(uint32_t add, uint32_t value, unsigned size) {
    const uint32_t setup = g_emulator->m_mem->readHardwareRegister<0x1018>();
    const unsigned step = (setup & c_busAutoIncrement) ? 1 : 0;
    const auto port = [](uint32_t address, uint8_t data) {
        g_emulator->m_mem->m_hard[address & 0xffff] = data;
        switch (address & 3) {
            case 0:
                g_emulator->m_cdrom->write0(data);
                break;
            case 1:
                g_emulator->m_cdrom->write1(data);
                break;
            case 2:
                g_emulator->m_cdrom->write2(data);
                break;
            default:
                g_emulator->m_cdrom->write3(data);
                break;
        }
    };
    if (setup & c_busIs16Bits) {
        // Only the upper half has the byte, and nobody listens there.
        if ((size == 1) && (add & 1)) return;
        value <<= (add & 1) * 8;
        for (unsigned i = 0; i < pieces(size); i++) port(add + i * 2 * step, value >> (i * 16));
        return;
    }
    for (unsigned i = 0; i < size; i++) port(add + i * step, value >> (i * 8));
}

// The BIOS sets this up before anything else. Without one it still is 0.
uint32_t PCSX::HW::spuBus() {
    const uint32_t setup = g_emulator->m_mem->readHardwareRegister<0x1014>();
    return setup == 0 ? c_busIs16Bits | c_busAutoIncrement : setup;
}

// The SPU always moves a halfword and has no address bit 0. On an 8-bit bus the lower half of it is what counts, and
// the upper half reads as ones to the SPU.
uint32_t PCSX::HW::readSPU(uint32_t add, unsigned size) {
    const uint32_t setup = spuBus();
    const unsigned step = (setup & c_busAutoIncrement) ? 1 : 0;
    const auto halfword = [](uint32_t address) -> uint32_t { return g_emulator->m_spu->readRegister(address & ~1); };
    uint32_t value = 0;
    if (setup & c_busIs16Bits) {
        // With three bytes, a console gives what was on the upper half of the bus last for those of the second
        // halfword. They are loaded here.
        const unsigned shift = (add & 1) * 8;
        value = halfword(add) >> shift;
        if (shift + size * 8 > 16) value |= halfword(add + 2 * step) << (16 - shift);
        return value;
    }
    for (unsigned i = 0; i < size; i++) value |= (halfword(add + i * step) & 0xff) << (i * 8);
    return value;
}

void PCSX::HW::writeSPU(uint32_t add, uint32_t value, unsigned size) {
    const uint32_t setup = spuBus();
    const unsigned step = (setup & c_busAutoIncrement) ? 1 : 0;
    const auto halfword = [size](uint32_t address, uint16_t data) {
        address &= ~1;
        recordSPUWrite(address & 0x1fffffff, data, size == 1 ? 8 : 16);
        uint16_t* ptr = (uint16_t*)&g_emulator->m_mem->m_hard[address & 0xffff];
        *ptr = SWAP_LEu16(data);
        g_emulator->m_spu->writeRegister(address, data);
    };
    if (setup & c_busIs16Bits) {
        // At an even address, both bytes of the CPU register arrive. Nothing does at an odd one.
        if ((size == 1) && (add & 1)) {
            recordSPUWrite(add & 0x1fffffff, value, 8);
            return;
        }
        value <<= (add & 1) * 8;
        for (unsigned i = 0; i < pieces(size); i++) halfword(add + i * 2 * step, value >> (i * 16));
        return;
    }
    for (unsigned i = 0; i < size; i++) halfword(add + i * step, 0xff00 | ((value >> (i * 8)) & 0xff));
}

bool PCSX::HW::seesByteCount(uint32_t address) {
    const uint32_t segment = address >> 29;
    if ((segment != 0) && (segment != 4) && (segment != 5)) return false;
    const uint32_t hwadd = address & 0x1fffffff;
    return isCDRomPort(hwadd) || isSPURegister(hwadd) || isSerialData(hwadd);
}

uint32_t PCSX::HW::readBytes(uint32_t address, uint32_t byteMask) {
    const unsigned first = std::countr_zero(byteMask), size = std::popcount(byteMask);
    const uint32_t hwadd = address & 0x1fffffff;
    if (isCDRomPort(hwadd)) return readCDRom(address + first, size) << (first * 8);
    if (isSPURegister(hwadd)) return readSPU(address + first, size) << (first * 8);
    return readSerialData(hwadd, size == 4);
}

void PCSX::HW::writeBytes(uint32_t address, uint32_t value, uint32_t byteMask) {
    const unsigned first = std::countr_zero(byteMask), size = std::popcount(byteMask);
    const uint32_t hwadd = address & 0x1fffffff;
    if (isCDRomPort(hwadd)) {
        writeCDRom(address + first, value >> (first * 8), size);
    } else if (isWritableSPURegister(hwadd)) {
        writeSPU(address + first, value >> (first * 8), size);
    } else {
        write32(address, value);
    }
}

uint8_t PCSX::HW::read8(uint32_t add) {
    uint8_t hard;
    uint32_t hwadd = add & 0x1fffffff;

    if (isGPUPort(hwadd)) return readGPUPort(hwadd);
    if (isCDRomPort(hwadd)) return readCDRom(hwadd, 1);
    if (isSerialRegister(hwadd)) return read16(hwadd & ~1) >> ((hwadd & 1) * 8);
    if (readsAsWord(hwadd)) return read32(hwadd & ~3) >> ((hwadd & 3) * 8);
    if (isSerialData(hwadd)) return readSerialData(hwadd, false) >> ((hwadd & 3) * 8);
    hwadd = unmirrorCHCR(hwadd);

    switch (hwadd) {
        case 0x1f801054:  // stat register
            hard = g_emulator->m_sio1->readStat8();
            // Log command below is overly spammy
            break;
        case 0x1f801045:
        case 0x1f801046:
        case 0x1f801047:
            hard = g_emulator->m_sio->readStatus32() >> ((hwadd & 3) * 8);
            break;
        case 0x1f801055:
        case 0x1f801056:
        case 0x1f801057:
            hard = g_emulator->m_sio1->readStat32() >> ((hwadd & 3) * 8);
            break;
        case 0x1f802040:
            hard = 2;
            break;
        case 0x1f802080:
            hard = 0x50;
            break;
        case 0x1f802081:
            hard = 0x43;
            break;
        case 0x1f802082:
            hard = 0x53;
            break;
        case 0x1f802083:
            hard = 0x58;
            break;
        case 0x1f802088:
            hard = g_emulator->m_debug->m_checkKernel;
            break;
        default:
            if (readsAllOnes(hwadd)) return 0xff;
            if (isSPURegister(hwadd)) return readSPU(add, 1);
            hard = g_emulator->m_mem->m_hard[hwadd & 0xffff];
            return hard;
    }

    return hard;
}

uint16_t PCSX::HW::read16(uint32_t add) {
    uint16_t hard;
    uint32_t hwadd = add & 0x1fffffff;

    if (isGPUPort(hwadd)) return readGPUPort(hwadd);
    if (isCDRomPort(hwadd)) return readCDRom(hwadd, 2);
    if (readsAsWord(hwadd)) return read32(hwadd & ~3) >> ((hwadd & 2) * 8);
    if (isSerialData(hwadd)) return readSerialData(hwadd, false) >> ((hwadd & 2) * 8);
    hwadd = unmirrorCHCR(hwadd);

    switch (hwadd) {
        case 0x1f801070: {
            uint32_t hard = g_emulator->m_mem->readHardwareRegister<Memory::ISTAT>();
            return hard;
        }
        case 0x1f801074: {
            uint32_t hard = g_emulator->m_mem->readHardwareRegister<Memory::IMASK>();
            return hard;
        }
        case 0x1f801044:
            hard = g_emulator->m_sio->readStatus16();
            break;
        case 0x1f801046:
            hard = g_emulator->m_sio->readStatus32() >> 16;
            break;
        case 0x1f801048:
            hard = g_emulator->m_sio->readMode16();
            break;
        case 0x1f80104a:
            hard = g_emulator->m_sio->readCtrl16();
            break;
        case 0x1f80104e:
            hard = g_emulator->m_sio->readBaud16();
            break;
        case 0x1f801054:  // stat register
            hard = g_emulator->m_sio1->readStat16();
            // Log command below is overly spammy
            break;
        case 0x1f801056:
            hard = g_emulator->m_sio1->readStat32() >> 16;
            break;
        case 0x1f801058:  // mode register
            hard = g_emulator->m_sio1->readMode16();
            break;
        case 0x1f80105a:  // control register
            hard = g_emulator->m_sio1->readCtrl16();
            break;
        case 0x1f80105c:  // guizmo register
            hard = g_emulator->m_sio1->readGuizmo16();
            break;
        case 0x1f80105e:  // baudrate register
            hard = g_emulator->m_sio1->readBaud16();
            break;
            /* Fixes Armored Core misdetecting the Link cable being detected.
             * We want to turn that thing off and force it to do local multiplayer instead.
             * Thanks Sony for the fix, they fixed it in their PS Classic fork.
             */
            /* Stat's value set in SIO1/m_sio1, Armored Core local multiplayer is working.
            case 0x1f801054:
                return 0x80;
            */

            // case 0x1f802030: hard =   //int_2000????
            // case 0x1f802040: hard =//dip switches...??

        case 0x1f802080:
            hard = 0x4350;
            break;
        case 0x1f802082:
            hard = 0x5853;
            break;

        default:
            if (isSPURegister(hwadd)) {
                hard = readSPU(add, 2);
            } else if (readsAllOnes(hwadd)) {
                hard = 0xffff;
            } else {
                uint16_t* ptr = (uint16_t*)&g_emulator->m_mem->m_hard[hwadd & 0xffff];
                hard = *ptr;
            }
            return hard;
    }

    uint16_t* ptr = (uint16_t*)&g_emulator->m_mem->m_hard[add & 0xffff];
    return hard;
}

uint32_t PCSX::HW::read32(uint32_t add) {
    uint32_t hard;
    uint32_t hwadd = add & 0x1fffffff;

    if (isCDRomPort(hwadd)) return readCDRom(hwadd, 4);
    if (isSerialRegister(hwadd)) return read16(hwadd) | uint32_t(read16(hwadd + 2)) << 16;
    hwadd = unmirrorCHCR(hwadd);

    switch (hwadd) {
        case 0x1f801008: {
            hard = g_emulator->m_mem->readHardwareRegister<0x1008>();
            return hard;
        }
        case 0x1f801040:
            hard = g_emulator->m_sio->readData(true);
            break;
        case 0x1f801044:
            hard = g_emulator->m_sio->readStatus32();
            break;
        case 0x1f801050:  // rx/tx data register
            hard = g_emulator->m_sio1->readData(true);
            break;
        case 0x1f801054:  // stat register
            hard = g_emulator->m_sio1->readStat32();
            // Log command below is overly spammy
            break;
        case 0x1f8010f8:
            return readDMAArbitration();
        case 0x1f8010fc:
            return 0;
        case 0x1f801060: {
            hard = g_emulator->m_mem->readHardwareRegister<0x1060>();
            return hard;
        }
        case 0x1f801070: {
            hard = g_emulator->m_mem->readHardwareRegister<Memory::ISTAT>();
            return hard;
        }
        case 0x1f801074: {
            hard = g_emulator->m_mem->readHardwareRegister<Memory::IMASK>();
            return hard;
        }
        case 0x1f801810:
            hard = g_emulator->m_gpu->readData();
            break;
        case 0x1f801814:
            hard = PCSX::g_emulator->m_gpu->readStatusFromBus();
            break;

        case 0x1f801820:
            hard = g_emulator->m_mdec->read0();
            break;
        case 0x1f801824:
            hard = g_emulator->m_mdec->read1();
            break;
        // time for rootcounters :)
        case 0x1f801100:
            hard = g_emulator->m_counters->readCounter(0);
            break;
        case 0x1f801104:
            hard = g_emulator->m_counters->readMode(0);
            break;
        case 0x1f801108:
            hard = g_emulator->m_counters->readTarget(0);
            break;
        case 0x1f801110:
            hard = g_emulator->m_counters->readCounter(1);
            break;
        case 0x1f801114:
            hard = g_emulator->m_counters->readMode(1);
            break;
        case 0x1f801118:
            hard = g_emulator->m_counters->readTarget(1);
            break;
        case 0x1f801120:
            hard = g_emulator->m_counters->readCounter(2);
            break;
        case 0x1f801124:
            hard = g_emulator->m_counters->readMode(2);
            break;
        case 0x1f801128:
            hard = g_emulator->m_counters->readTarget(2);
            break;
        case 0x1f801014:
            hard = g_emulator->m_mem->readHardwareRegister<0x1014>();
            return hard;
        case 0x1f802080:
            hard = 0x58534350;
            break;
        case 0x1f80208c: {
            uint32_t size = g_emulator->m_cpu->m_regs.GPR.n.a0;
            hard = g_emulator->m_mem->msanAlloc(size);
            break;
        }
        case 0x1f802090: {
            uint32_t ptr = g_emulator->m_cpu->m_regs.GPR.n.a0;
            uint32_t size = g_emulator->m_cpu->m_regs.GPR.n.a1;
            hard = g_emulator->m_mem->msanRealloc(ptr, size);
            break;
        }
        case 0x1f802094: {
            uint32_t headerAddr = g_emulator->m_cpu->m_regs.GPR.n.a0;
            PSXAddress headerAddrInfo(headerAddr);
            switch (headerAddrInfo.type) {
                case PSXAddress::Type::RAM:
                case PSXAddress::Type::MSAN: {
                    uint32_t ptr = g_emulator->m_mem->read32(headerAddr) & 0xffffff;
                    if (ptr == PCSX::Memory::c_msanChainMarker) {
                        return g_emulator->m_mem->msanGetChainPtr(headerAddr);
                    } else {
                        return ptr;
                    }
                }
                default: {
                    g_system->printf(_("Called msanGetChainPtr with invalid header pointer %8.8lx\n"), headerAddr);
                    g_system->testQuit(PCSX::Memory::c_msanExitCode);
                    return 0xffffffff;
                }
            }
        }
        default: {
            if (readsAllOnes(hwadd)) return 0xffffffff;
            if (isSPURegister(hwadd)) return readSPU(add, 4);
            uint32_t* ptr = (uint32_t*)&g_emulator->m_mem->m_hard[hwadd & 0xffff];
            hard = SWAP_LEu32(*ptr);
            return hard;
        }
    }
    uint32_t* ptr = (uint32_t*)&g_emulator->m_mem->m_hard[hwadd & 0xffff];
    *ptr = hard;
    return hard;
}

void PCSX::HW::writeDPCR(uint32_t value) {
    auto& mem = g_emulator->m_mem;
    const bool otcWasEnabled = mem->isDMAEnabled<6>();
    const bool spuWasEnabled = mem->isDMAEnabled<4>();
    mem->writeHardwareRegister<0x10f0>(value);
    // Enabling DMA6 or DMA4 starts a transfer already latched in its CHCR, or lets it go on
    // (SCPH-1001, 5501, 7001). The other channels have not been measured.
    if (!otcWasEnabled && mem->isDMAEnabled<6>() && mem->isDMABusy<6>()) dmaExec<6>(mem->getCHCR<6>());
    if (!spuWasEnabled && mem->isDMAEnabled<4>() && mem->isDMABusy<4>()) {
        if (g_emulator->m_spu->getDMAWaiting()) {
            dma4Resume();
        } else if (!g_emulator->m_cpu->isScheduled(Schedule::SPUDMA)) {
            dmaExec<4>(mem->getCHCR<4>());
        }
    }
}

void PCSX::HW::write8(uint32_t add, uint32_t rawvalue) {
    uint8_t value = (uint8_t)rawvalue;
    uint32_t hwadd = add & 0x1fffffff;

    const uint32_t bus = rawvalue << ((hwadd & 3) * 8);
    if (takesWholeWord(hwadd)) {
        write32(add & ~3, bus);
        return;
    }
    if (isSerialRegister(hwadd)) {
        writeSerial(hwadd, bus);
        return;
    }
    if (isSerialStatus(hwadd)) return;
    if (isCDRomPort(hwadd)) {
        writeCDRom(hwadd, value, 1);
        return;
    }

    switch (hwadd) {
        case 0x1f801050:  // rx/tx data register
            g_emulator->m_sio1->writeData8(value);
            break;
        case 0x1f802041:
            g_system->log(LogClass::HARDWARE, "BIOS Trace1: 0x%02x\n", value);
            break;
        case 0x1f802042:
            g_system->log(LogClass::HARDWARE, "BIOS Trace2: 0x%02x\n", value);
            break;
        case 0x1f802080:
            g_system->biosPutc(value);
            break;
        case 0x1f802081:
            if (value == 0) {
                g_system->pause();
            } else {
                auto L = *g_emulator->m_lua;
                auto top = L.gettop();
                L.getfieldtable("PCSX", LUA_GLOBALSINDEX);
                L.getfieldtable("execSlots");
                L.push(lua_Number(value));
                L.gettable();
                if (L.isfunction()) {
                    try {
                        L.pcall();
                    } catch (...) {
                    }
                }
                while (top != L.gettop()) L.pop();
            }
            break;
        case 0x1f802088:
            g_emulator->m_debug->m_checkKernel = value;
            break;
        case 0x1f802089:
            g_emulator->m_mem->initMsan(value);
            break;
        default:
            if (isWritableSPURegister(hwadd)) {
                writeSPU(add, rawvalue, 1);
                return;
            }

            g_emulator->m_mem->m_hard[hwadd & 0xffff] = value;
            return;
    }
    g_emulator->m_mem->m_hard[hwadd & 0xffff] = value;
}

void PCSX::HW::write16(uint32_t add, uint32_t rawvalue) {
    uint16_t value = (uint16_t)rawvalue;
    uint32_t hwadd = add & 0x1fffffff;

    const uint32_t bus = rawvalue << ((hwadd & 3) * 8);
    if (takesWholeWord(hwadd)) {
        write32(add & ~3, bus);
        return;
    }
    if (isSerialRegister(hwadd)) {
        writeSerial(hwadd, bus);
        return;
    }
    if (isSerialStatus(hwadd)) return;
    if (isCDRomPort(hwadd)) {
        writeCDRom(hwadd, rawvalue, 2);
        return;
    }

    switch (hwadd) {
        case 0x1f801050:                                     // rx/tx data register
            g_emulator->m_sio1->writeData8((uint8_t)value);  // 8-bit reg, ignore upper 8 bits
            break;
        case 0x1f802082:
            g_system->testQuit((int16_t)value);
            break;
        default:
            if (isWritableSPURegister(hwadd)) {
                writeSPU(add, value, 2);
                return;
            }
            break;
    }
    uint16_t* ptr = (uint16_t*)&g_emulator->m_mem->m_hard[hwadd & 0xffff];
    *ptr = SWAP_LEu16(value);
}

inline void PCSX::HW::dma0(uint32_t madr, uint32_t bcr, uint32_t chcr) { g_emulator->m_mdec->dma0(madr, bcr, chcr); }

inline bool PCSX::HW::dma0Waits() const { return g_emulator->m_mdec->dma0Waits(); }

inline bool PCSX::HW::dma1(uint32_t madr, uint32_t bcr, uint32_t chcr) {
    return g_emulator->m_mdec->dma1(madr, bcr, chcr);
}

inline bool PCSX::HW::dma2(uint32_t madr, uint32_t bcr, uint32_t chcr) {
    return g_emulator->m_gpu->dma(madr, bcr, chcr);
}

inline void PCSX::HW::dma3(uint32_t madr, uint32_t bcr, uint32_t chcr) { g_emulator->m_cdrom->dma(madr, bcr, chcr); }

void PCSX::HW::write32(uint32_t add, uint32_t value) {
    uint32_t hwadd = add & 0x1fffffff;

    if ((hwadd >= 0x1f801000) && (hwadd <= 0x1f801020)) value = memctrlBits(hwadd, value);

    if (isCDRomPort(hwadd)) {
        writeCDRom(hwadd, value, 4);
        return;
    }
    if (isSerialRegister(hwadd)) {
        writeSerial(hwadd, value);
        return;
    }
    if (isSerialStatus(hwadd)) return;
    hwadd = unmirrorCHCR(hwadd);

    switch (hwadd) {
        case 0x1f801008:
            break;
        case 0x1f801040:
            g_emulator->m_sio->write8((uint8_t)value);  // 8-bit reg, ignore upper 24 bits
            break;
        case 0x1f801050:
            g_emulator->m_sio1->writeData8((uint8_t)value);  // 8-bit reg, ignore upper 24 bits
            break;
        case 0x1f801010: {
            // Compiled code reads the ROM directly where it was in the window and one byte after the other, which this
            // can end. 0, the reset value, sets no window.
            constexpr uint32_t c_seen = 0x1f0000 | c_busIs16Bits | c_busAutoIncrement;
            const auto window = [](uint32_t delaySize) { return delaySize ? delaySize & c_seen : ~0u; };
            const uint32_t before = window(g_emulator->m_mem->readHardwareRegister<0x1010>());
            g_emulator->m_mem->writeHardwareRegister<0x1010>(value);
            if (window(value) != before) g_emulator->m_cpu->biuCacheFlush();
            break;
        }
        case 0x1f801060:
            g_emulator->m_mem->writeHardwareRegister<0x1060>(value);
            // Compiled code holds the host addresses that the old mapping gave.
            if (g_emulator->m_mem->setLuts()) g_emulator->m_cpu->biuCacheFlush();
            break;  // Ram size
        case 0x1f801070:
            if (g_emulator->settings.get<Emulator::SettingSpuIrq>()) g_emulator->m_mem->setIRQ(0x200);
            g_emulator->m_mem->clearIRQ(~value);
            return;
        case 0x1f801074:
            value &= 0x7ff;
            break;
        case 0x1f801080:
            g_emulator->m_mem->setMADR<0>(value);
            return;
        case 0x1f801088:
            dmaExec<0>(value);  // DMA0 chcr (MDEC in DMA)
            return;
        case 0x1f801090:
            g_emulator->m_mem->setMADR<1>(value);
            return;
        case 0x1f801098:
            dmaExec<1>(value);  // DMA1 chcr (MDEC out DMA)
            return;
        case 0x1f8010a0:
            g_emulator->m_mem->setMADR<2>(value);
            return;
        case 0x1f8010a8:
            dmaExec<2>(value);  // DMA2 chcr (GPU DMA)
            return;
        case 0x1f8010b0:
            g_emulator->m_mem->setMADR<3>(value);
            return;
        case 0x1f8010b8:
            dmaExec<3>(value);  // DMA3 chcr (CDROM DMA)
            return;
        case 0x1f8010c0:
            g_emulator->m_mem->setMADR<4>(value);
            return;
        case 0x1f8010c8:
            dmaExec<4>(value);  // DMA4 chcr (SPU DMA)
            return;
        case 0x1f8010d0:
            g_emulator->m_mem->setMADR<5>(value);
            return;
        case 0x1f8010d8:  // DMA5 chcr (PIO DMA), which moves nothing
            g_emulator->m_mem->setCHCR<5>(value & c_chcrMask);
            return;
        case 0x1f8010e0:
            g_emulator->m_mem->setMADR<6>(value);
            return;
        case 0x1f8010e8:
            dmaExec<6>(value);  // DMA6 chcr (OT clear)
            return;
        case 0x1f8010f0:
            writeDPCR(value);
            break;
        case 0x1f8010f4: {
            auto& mem = g_emulator->m_mem;
            uint32_t icr = mem->readHardwareRegister<Memory::DMA_ICR>();
            uint32_t ack = value & 0b0'1111111'000000000'000000000'000000;
            bool wasNotTriggered = (icr & 0x80000000) == 0;
            bool isTriggered = false;
            bool hasError = value & 0x00008000;
            bool isEnabled = value & 0x00800000;
            ack ^= 0b0'1111111'000000000'000000000'000000;
            value &= 0b0'0000000'111111111'000000000'111111;
            icr &= ack;
            icr |= value;
            if (((icr & 0x7f008000) != 0) && (hasError || isEnabled)) {
                icr |= 0x80000000;
                isTriggered = true;
            }
            mem->writeHardwareRegister<Memory::DMA_ICR>(icr);
            if (wasNotTriggered && isTriggered) {
                mem->setIRQ(8);
            };
            return;
        }
        case 0x1f8010f8:
        case 0x1f8010fc:
            return;
        case 0x1f801014:
            g_emulator->m_mem->writeHardwareRegister<0x1014>(value);
            break;
        case 0x1f801810:
            g_emulator->m_gpu->writeData(value);
            break;
        case 0x1f801814:
            g_emulator->m_gpu->writeStatus(value);
            break;
        case 0x1f801820:
            g_emulator->m_mdec->write0(value);
            break;
        case 0x1f801824:
            g_emulator->m_mdec->write1(value);
            break;
        case 0x1f801100:
            g_emulator->m_counters->writeCounter(0, value & 0xffff);
            break;
        case 0x1f801104:
            g_emulator->m_counters->writeMode(0, value);
            break;
        case 0x1f801108:
            g_emulator->m_counters->writeTarget(0, value & 0xffff);
            break;  //  HW_DMA_ICR&= SWAP_LE32((~value)&0xff000000);
        case 0x1f801110:
            g_emulator->m_counters->writeCounter(1, value & 0xffff);
            break;
        case 0x1f801114:
            g_emulator->m_counters->writeMode(1, value);
            break;
        case 0x1f801118:
            g_emulator->m_counters->writeTarget(1, value & 0xffff);
            break;
        case 0x1f801120:
            g_emulator->m_counters->writeCounter(2, value & 0xffff);
            break;
        case 0x1f801124:
            g_emulator->m_counters->writeMode(2, value);
            break;
        case 0x1f801128:
            g_emulator->m_counters->writeTarget(2, value & 0xffff);
            break;
        case 0x1f802084: {
            IO<File> memFile = g_emulator->m_mem->getMemoryAsFile();
            memFile->rSeek(value);
            g_system->message("%s", memFile->gets<false>());
            break;
        }
        case 0x1f80208c: {
            g_emulator->m_mem->msanFree(value);
            break;
        }
        case 0x1f8020a0: {
            g_emulator->m_mem->m_psyqoHeapMetadata = value;
            break;
        }
        case 0x1f8020a4: {
            GuestCommand::dispatch(value);
            break;
        }
        case 0x1f802094: {
            PSXAddress headerAddrInfo(value);
            switch (headerAddrInfo.type) {
                case PSXAddress::Type::RAM:
                case PSXAddress::Type::MSAN: {
                    uint32_t ptrToNext = g_emulator->m_cpu->m_regs.GPR.n.a0;
                    uint32_t wordCount = g_emulator->m_cpu->m_regs.GPR.n.a1;
                    uint32_t markerValue = g_emulator->m_mem->msanSetChainPtr(value, ptrToNext, wordCount);
                    g_emulator->m_mem->write32(value, markerValue);
                    return;
                }
                default: {
                    g_system->printf(_("Called msanSetChainPtr with invalid header pointer %8.8lx\n"), value);
                    g_system->testQuit(PCSX::Memory::c_msanExitCode);
                    return;
                }
            }
        }
        default: {
            if (isWritableSPURegister(hwadd)) {
                writeSPU(add, value, 4);
                return;
            }

            uint32_t* ptr = (uint32_t*)&g_emulator->m_mem->m_hard[hwadd & 0xffff];
            *ptr = SWAP_LEu32(value);
            return;
        }
    }
    uint32_t* ptr = (uint32_t*)&g_emulator->m_mem->m_hard[hwadd & 0xffff];
    *ptr = SWAP_LEu32(value);
}
