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

// What SB, SH, SW, SWL and SWR leave in the I/O registers. The CPU puts the whole register on the bus, shifted up to
// the address, and most devices don't look at the width. The values are those of a console: nugget
// tests/bus/partial-writes.

#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>

#include "core/gpu.h"
#include "core/psxcounters.h"
#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "spu/interface.h"
#include "tests/test-system.h"

namespace {

using namespace PCSX;

enum class Op { SW, SH, SB, SWL, SWR };
struct Store {
    Op op;
    uint32_t offset;
    int shift;  // Of the CPU register on the bus, up when positive
    int half;   // The SPU register that takes it: 0, 1, 2 for both, -1 for none
};
constexpr Store c_stores[] = {
    {Op::SW, 0, 0, 2},  {Op::SH, 0, 0, 0},   {Op::SH, 2, 16, 1},   {Op::SB, 0, 0, 0},    {Op::SB, 1, 8, -1},
    {Op::SB, 2, 16, 1}, {Op::SB, 3, 24, -1}, {Op::SWL, 0, -24, 0}, {Op::SWL, 1, -16, 0}, {Op::SWL, 2, -8, 0},
    {Op::SWL, 3, 0, 2}, {Op::SWR, 0, 0, 2},  {Op::SWR, 1, 8, 0},   {Op::SWR, 2, 16, 1},  {Op::SWR, 3, 24, -1},
};
constexpr uint32_t c_bases[] = {0x00000000, 0xffffffff, 0x11223344};
constexpr uint32_t c_sources[] = {0xaabbccdd, 0xfedcba98};

constexpr uint32_t onBus(uint32_t value, int shift) { return shift < 0 ? value >> -shift : value << shift; }

class NarrowStores : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldSystem = g_system;
        m_oldEmulator = g_emulator;
        g_system = &m_system;
        m_emulator = std::make_unique<Emulator>();
        g_emulator = m_emulator.get();
        m_emulator->settings.get<Emulator::SettingDynarec>().value = false;
        ASSERT_NE(m_emulator->m_mem->init(), -1);
        ASSERT_TRUE(R3000Acpu::psxInit());
        memset(&m_emulator->m_cpu->m_regs, 0, sizeof(m_emulator->m_cpu->m_regs));
        m_spu = static_cast<SPU::impl*>(m_emulator->m_spu.get());
        m_spu->init();
        ASSERT_TRUE(m_spu->openSynchronous());
        m_emulator->m_gpu = GPU::getSoft();
        ASSERT_EQ(m_emulator->m_gpu->init(nullptr), 0);
        m_emulator->m_counters->init();
        mem().write32(0xfffe0130, 0x1e988);
    }
    void TearDown() override {
        if (m_emulator) {
            if (m_emulator->m_gpu) m_emulator->m_gpu->shutdown();
            if (m_spu) m_spu->close();
            m_emulator->m_cpu->psxShutdown();
            m_emulator->m_mem->shutdown();
            m_emulator.reset();
        }
        g_emulator = m_oldEmulator;
        g_system = m_oldSystem;
    }

    Memory& mem() { return *m_emulator->m_mem; }
    // As the CPU does it.
    void store(const Store& s, uint32_t address, uint32_t value) {
        const uint32_t bits = s.offset * 8;
        switch (s.op) {
            case Op::SW:
                mem().write32(address, value);
                break;
            case Op::SH:
                mem().write16(address + s.offset, value);
                break;
            case Op::SB:
                mem().write8(address + s.offset, value);
                break;
            case Op::SWL: {
                const uint32_t kept = mem().read32Preserved(address) & ~(0xffffffffu >> (24 - bits));
                mem().write32Masked(address, (value >> (24 - bits)) | kept, Memory::leftByteMask(s.offset));
                break;
            }
            case Op::SWR: {
                const uint32_t kept = mem().read32Preserved(address) & ~(0xffffffffu << bits);
                mem().write32Masked(address, (value << bits) | kept, Memory::rightByteMask(s.offset));
                break;
            }
        }
    }
    void expectWholeWord(uint32_t address, uint32_t mask, uint32_t always = 0) {
        for (const uint32_t base : c_bases) {
            for (const uint32_t source : c_sources) {
                for (unsigned i = 0; i < std::size(c_stores); i++) {
                    mem().write32(address, base);
                    store(c_stores[i], address, source);
                    ASSERT_EQ(mem().read32(address), (onBus(source, c_stores[i].shift) & mask) | always)
                        << std::hex << address << " over " << base << ", store " << std::dec << i;
                }
            }
        }
    }

    Tests::TestSystem m_system;
    System* m_oldSystem = nullptr;
    Emulator* m_oldEmulator = nullptr;
    std::unique_ptr<Emulator> m_emulator;
    SPU::impl* m_spu = nullptr;
};

}  // namespace

TEST_F(NarrowStores, RegistersInTheCPUTakeTheWholeWord) {
    expectWholeWord(0xbf801000, 0x00ffffff, 0x1f000000);
    expectWholeWord(0xbf801008, 0xaf1fffff);
    expectWholeWord(0xbf801010, 0x2f1fffff);
    expectWholeWord(0xbf801020, 0x0003ffff);
    expectWholeWord(0xbf801074, 0x000007ff);
    expectWholeWord(0xbf8010a0, 0x00ffffff);
    expectWholeWord(0xbf8010f0, 0xffffffff);
    expectWholeWord(0xbf801128, 0x0000ffff);
}

// The one register in there that looks at the width.
TEST_F(NarrowStores, BlockControlTakesTheBytesStored) {
    mem().write32(0xbf8010a4, 0x11223344);
    mem().write8(0xbf8010a5, 0xaabbccdd);
    EXPECT_EQ(mem().read32(0xbf8010a4), 0x1122dd44u);
    mem().write16(0xbf8010a6, 0xaabbccdd);
    EXPECT_EQ(mem().read32(0xbf8010a4), 0xccdddd44u);
}

TEST_F(NarrowStores, ChannelControlAndItsMirror) {
    mem().write32(0xbf8010a8, 0x00550203);
    EXPECT_EQ(mem().read32(0xbf8010ac), 0x00550203u);
    mem().write8(0xbf8010ae, 0x00220011);
    EXPECT_EQ(mem().read32(0xbf8010a8), 0x00110000u);
    EXPECT_EQ(mem().read16(0xbf8010ae), 0x0011u);
}

TEST_F(NarrowStores, SPUTakesOneHalfword) {
    for (const uint32_t address : {0xbf801d80u, 0xbf801c00u}) {
        for (const uint32_t source : c_sources) {
            for (unsigned i = 0; i < std::size(c_stores); i++) {
                const auto& s = c_stores[i];
                mem().write16(address, 0x3344);
                mem().write16(address + 2, 0x3344);
                store(s, address, source);
                const uint32_t bus = onBus(source, s.shift);
                EXPECT_EQ(mem().read16(address), (s.half == 0) || (s.half == 2) ? bus & 0xffff : 0x3344u) << i;
                EXPECT_EQ(mem().read16(address + 2), (s.half == 1) || (s.half == 2) ? bus >> 16 : 0x3344u) << i;
            }
        }
    }
}

// Odd addresses count here, and a word store misses the upper register.
TEST_F(NarrowStores, SerialPortsTakeOneHalfword) {
    struct Pair {
        uint32_t address, lowBits, highBits;
    };
    static constexpr Pair c_pairs[] = {
        {0xbf801048, 0x013f, 0x3f2b}, {0xbf80104c, 0x0000, 0xffff}, {0xbf801058, 0x00ff, 0x1f2f}};
    for (const auto& pair : c_pairs) {
        for (const uint32_t source : {0x1a0d3a0cu, 0x05210313u}) {
            for (unsigned i = 0; i < std::size(c_stores); i++) {
                const auto& s = c_stores[i];
                mem().write16(pair.address + 2, 0);
                mem().write16(pair.address, 0);
                store(s, pair.address, source);
                const uint32_t bus = onBus(source, s.shift);
                const bool high = (s.offset >= 2) && (s.op != Op::SWL);
                EXPECT_EQ(mem().read16(pair.address), high ? 0 : bus & pair.lowBits) << pair.address << ' ' << i;
                EXPECT_EQ(mem().read16(pair.address + 2) & pair.highBits, high ? (bus >> 16) & pair.highBits : 0)
                    << pair.address << ' ' << i;
            }
        }
    }
}

// The baud rate timer above bit 10 goes on.
TEST_F(NarrowStores, SerialStatusIsReadOnly) {
    for (const uint32_t address : {0xbf801044u, 0xbf801054u}) {
        const uint32_t before = mem().read32(address) & 0x3ff;
        for (const auto& s : c_stores) store(s, address, 0xffffffff);
        EXPECT_EQ(mem().read32(address) & 0x3ff, before);
        mem().write32(address, 0);
        EXPECT_EQ(mem().read32(address) & 0x3ff, before);
    }
}

TEST_F(NarrowStores, CacheControlTakesStoresToItsOwnAddress) {
    mem().write8(0xfffe0130, 0x0001e188);
    EXPECT_EQ(mem().read32(0xfffe0130), 0x0001e188u);
    mem().write16(0xfffe0130, 0x0001e988);
    EXPECT_EQ(mem().read32(0xfffe0130), 0x0001e988u);
    mem().write8(0xfffe0131, 0xe1);
    mem().write16(0xfffe0132, 0x25);
    EXPECT_EQ(mem().read32(0xfffe0130), 0x0001e988u);
}

// The channel served last goes to the end of the line. The values are from consoles, after boot.
TEST_F(NarrowStores, DMAArbitrationState) {
    mem().write32(0xbf8010f0, 0x07654321);
    EXPECT_EQ(mem().read32(0xbf8010f8), 0x0bfac688u);
    for (const auto& s : c_stores) store(s, 0xbf8010f8, 0xffffffff);
    EXPECT_EQ(mem().read32(0xbf8010f8), 0x0bfac688u);
    mem().write32(0xbf8010f0, 0x12345678);
    EXPECT_EQ(mem().read32(0xbf8010f8) >> 24, 0x17u);
    mem().write32(0xbf8010f0, 0);
    EXPECT_EQ(mem().read32(0xbf8010f8) >> 24, 0x7fu);
    mem().write32(0xbf8010f0, 0x0fedcba9);
    const auto clearTable = [this]() {
        mem().write32(0xbf8010e0, 0x00100000);
        mem().write32(0xbf8010e4, 4);
        mem().write32(0xbf8010e8, 0x11000002);
    };
    clearTable();
    EXPECT_EQ(mem().read32(0xbf8010f8) & 0xffffff, 0xe358d1u);
    clearTable();
    EXPECT_EQ(mem().read32(0xbf8010f8) & 0xffffff, 0xe358d1u);
}

// Its turn comes when it moves something, not when it is started.
TEST_F(NarrowStores, DMA2WaitingIsNotServed) {
    mem().write32(0xbf8010f0, 0x0fedcba9);
    const uint32_t before = mem().read32(0xbf8010f8);
    mem().write32(0xbf801814, 0x04000000);
    mem().write32(0xbf8010a0, 0x00100000);
    mem().write32(0xbf8010a4, 0x00010004);
    mem().write32(0xbf8010a8, 0x01000201);
    EXPECT_EQ(mem().read32(0xbf8010f8), before);
    mem().write32(0xbf801814, 0x04000002);
    EXPECT_EQ((mem().read32(0xbf8010f8) >> 6) & 7, 0u);
    EXPECT_NE(mem().read32(0xbf8010f8), before);
    mem().write32(0xbf8010a8, 0);

    // A polygon the CPU has begun keeps the request low.
    mem().write32(0xbf8010e0, 0x00100000);
    mem().write32(0xbf8010e4, 4);
    mem().write32(0xbf8010e8, 0x11000002);
    const uint32_t cleared = mem().read32(0xbf8010f8);
    mem().write32(0xbf801810, 0x20000000);
    mem().write32(0xbf8010a4, 0x00010004);
    mem().write32(0xbf8010a8, 0x01000201);
    EXPECT_EQ(mem().read32(0xbf8010f8), cleared);
    mem().write32(0xbf8010a8, 0);
}
