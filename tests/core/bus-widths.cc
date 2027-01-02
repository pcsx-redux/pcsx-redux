/***************************************************************************
 *   Copyright (C) 2027 PCSX-Redux authors                                 *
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

// What loads and stores of each width do where it matters: registers that change when they are read, the FIFO of SIO0,
// and the devices on the external bus with its width and auto increment bits changed. The values are those of consoles:
// nugget tests/bus/narrow-loads, tests/sio/sio0-data and tests/bus/bus-width.

#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>

#include "core/cdrom.h"
#include "core/gpu.h"
#include "core/psxcounters.h"
#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/sio.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "spu/interface.h"
#include "tests/test-system.h"

namespace {

using namespace PCSX;

enum class Op { Word, Half, Byte, Left, Right };
struct Access {
    Op op;
    uint32_t offset;
};
// The order of all tables below.
constexpr Access c_accesses[] = {
    {Op::Byte, 0}, {Op::Byte, 1},  {Op::Byte, 2},  {Op::Byte, 3},  {Op::Half, 0},
    {Op::Half, 2}, {Op::Word, 0},  {Op::Left, 0},  {Op::Left, 1},  {Op::Left, 2},
    {Op::Left, 3}, {Op::Right, 0}, {Op::Right, 1}, {Op::Right, 2}, {Op::Right, 3},
};
constexpr unsigned c_count = std::size(c_accesses);

class BusWidths : public ::testing::Test {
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
        mem().write32(0xbf801010, 0x0013243f);
        mem().write32(0xbf801014, 0x200931e1);
        mem().write32(0xbf801018, 0x00020843);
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
    // As the CPU does it, with 11223344h in the register before LWL and LWR.
    uint32_t load(const Access& a, uint32_t address) {
        const uint32_t bits = a.offset * 8;
        switch (a.op) {
            case Op::Word:
                return mem().read32(address, Memory::ReadType::Guest);
            case Op::Half:
                return mem().read16(address + a.offset, true);
            case Op::Byte:
                return mem().read8(address + a.offset, true);
            case Op::Left:
                return (mem().read32Masked(address, Memory::leftByteMask(a.offset)) << (24 - bits)) |
                       (0x11223344 & ((1u << (24 - bits)) - 1));
            default:
                return (mem().read32Masked(address, Memory::rightByteMask(a.offset)) >> bits) |
                       (bits ? 0x11223344 & ~(0xffffffff >> bits) : 0);
        }
    }
    void store(const Access& a, uint32_t address, uint32_t value) {
        const uint32_t bits = a.offset * 8;
        switch (a.op) {
            case Op::Word:
                mem().write32(address, value, true);
                break;
            case Op::Half:
                mem().write16(address + a.offset, value, true);
                break;
            case Op::Byte:
                mem().write8(address + a.offset, value, true);
                break;
            case Op::Left:
                mem().write32Masked(
                    address, (value >> (24 - bits)) | mem().read32Preserved(address) & ~(0xffffffffu >> (24 - bits)),
                    Memory::leftByteMask(a.offset));
                break;
            case Op::Right:
                mem().write32Masked(address, (value << bits) | mem().read32Preserved(address) & ~(0xffffffffu << bits),
                                    Memory::rightByteMask(a.offset));
                break;
        }
    }
    void wait(uint64_t cycles) {
        m_emulator->m_cpu->m_regs.cycle += cycles;
        m_emulator->m_cpu->branchTest();
    }

    Tests::TestSystem m_system;
    System* m_oldSystem = nullptr;
    Emulator* m_oldEmulator = nullptr;
    std::unique_ptr<Emulator> m_emulator;
    SPU::impl* m_spu = nullptr;
};

// Bits 12 and 13 of a delay/size register, in the order of the tables: 8 bits without auto increment, 16 bits without,
// 8 bits with it, 16 bits with it.
constexpr uint32_t setup(uint32_t delaySize, unsigned i) { return (delaySize & ~0x3000) | (i << 12); }

}  // namespace

TEST_F(BusWidths, EveryLoadOfATimerModeClearsItsFlag) {
    for (unsigned i = 0; i < c_count; i++) {
        mem().write32(0xbf801128, 0x20);
        mem().write32(0xbf801124, 0);
        wait(1000);
        const uint32_t before = load(c_accesses[i], 0xbf801124);
        if (i == 1) EXPECT_EQ(before, 0x0cu);
        EXPECT_EQ(mem().read32(0xbf801124) & 0x0800, 0u) << i;
    }
    mem().write32(0xbf801124, 0);
    wait(1000);
    EXPECT_EQ(mem().read32(0xbf801124) & 0x0800, 0x0800u);
}

// Nothing but narrow loads, so an old copy of the register shows.
TEST_F(BusWidths, NarrowLoadsOfACounter) {
    mem().write32(0xbf801124, 0);
    wait(0x1234);
    const uint32_t low = mem().read8(0xbf801120);
    wait(0x1000);
    // One more for the cycle of the load
    EXPECT_EQ(mem().read8(0xbf801120), low + 1);
    EXPECT_EQ(mem().read8(0xbf801121), 0x22u);
    EXPECT_EQ(mem().read16(0xbf801120) >> 8, 0x22u);
}

TEST_F(BusWidths, NarrowLoadsOfTheMDECStatus) {
    mem().write32(0xbf801824, 0x80000000);
    EXPECT_EQ(mem().read8(0xbf801827), 0x80u);
    EXPECT_EQ(mem().read8(0xbf801826), 0x04u);
    EXPECT_EQ(mem().read16(0xbf801826), 0x8004u);
}

// A short character has only its own bits, and the line is high without a device: FFh, 7Fh, 3Fh and 1Fh come in.
TEST_F(BusWidths, SIO0LoadsTakeOneByteOrFour) {
    static constexpr uint32_t c_expected[c_count] = {0x000000ff, 0x0000007f, 0x0000003f, 0x0000001f, 0x00007fff,
                                                     0x00001f3f, 0x1f3f7fff, 0xff223344, 0x7fff3344, 0x3f7fff44,
                                                     0x1f3f7fff, 0x1f3f7fff, 0x111f3f7f, 0x11221f3f, 0x1122331f};
    for (const int sent : {4, 8, 10}) {
        for (unsigned i = 0; i < c_count; i++) {
            mem().write16(0xbf80104a, 0x40);
            mem().write16(0xbf80104e, 0x88);
            for (int j = 0; j < sent; j++) {
                mem().write16(0xbf801048, 1 | ((3 - (j & 3)) << 2));
                mem().write16(0xbf80104a, 0x0005);
                mem().write8(0xbf801040, 0);
                wait(200);
                wait(2000);
            }
            EXPECT_EQ(load(c_accesses[i], 0xbf801040), c_expected[i]) << i;
            const bool whole = (i == 6) || (i == 10) || (i == 11);
            // What is left, one byte at a time, and whether STAT says that there is one.
            uint8_t fifo[16] = {0xff, 0x7f, 0x3f, 0x1f, 0xff, 0x7f, 0x3f, 0x1f};
            if (sent == 4) memset(fifo + 4, 0x1f, 4);
            if (sent == 10) fifo[7] = 0x7f;
            int left = std::min(sent, 8) - (whole ? 4 : 1);
            for (int j = whole ? 4 : 1; j < 11; j++, left--) {
                EXPECT_EQ((mem().read32(0xbf801044) >> 1) & 1, left > 0 ? 1u : 0u) << i << ' ' << j;
                EXPECT_EQ(mem().read8(0xbf801040), fifo[j]) << i << ' ' << j;
            }
        }
    }
}

// The bytes stay when the port is reset, but don't count.
TEST_F(BusWidths, SIO0ResetKeepsTheBytes) {
    mem().write16(0xbf801048, 0x000d);
    mem().write16(0xbf80104e, 0x88);
    mem().write16(0xbf80104a, 0x0005);
    mem().write8(0xbf801040, 0);
    wait(200);
    wait(2000);
    EXPECT_EQ(mem().read32(0xbf801044) & 2, 2u);
    mem().write16(0xbf80104a, 0x40);
    EXPECT_EQ(mem().read32(0xbf801044) & 2, 0u);
    EXPECT_EQ(mem().read32(0xbf801040), 0xffffffffu);
    EXPECT_EQ(mem().read32(0xbf801040), 0xffffffffu);
    EXPECT_EQ(mem().read32(0xbf801040), 0u);
}

TEST_F(BusWidths, LoadsFromTheROM) {
    static constexpr uint8_t c_rom[8] = {0x53, 0x6f, 0x6e, 0x79, 0x20, 0x43, 0x6f, 0x6d};
    // The third byte of LWL at +2 is left over from another load on a 16-bit bus, so it is masked out. The same goes
    // for the upper two of LWR at +1.
    static constexpr uint32_t c_expected[4][c_count] = {
        {0x53, 0x6f, 0x6e, 0x79, 0x5353, 0x6e6e, 0x53535353, 0x53223344, 0x53533344, 0x53535344, 0x53535353, 0x53535353,
         0x116f6f6f, 0x11226e6e, 0x11223379},
        {0x53, 0xff, 0x6e, 0xff, 0xff53, 0xff6e, 0xff53ff53, 0x53223344, 0xff533344, 0x00ff5344, 0xff53ff53, 0xff53ff53,
         0x110000ff, 0x1122ff6e, 0x112233ff},
        {0x53, 0x6f, 0x6e, 0x79, 0x6f53, 0x796e, 0x796e6f53, 0x53223344, 0x6f533344, 0x6e6f5344, 0x796e6f53, 0x796e6f53,
         0x11796e6f, 0x1122796e, 0x11223379},
        {0x53, 0xff, 0x6e, 0xff, 0xff53, 0xff6e, 0xff6eff53, 0x53223344, 0xff533344, 0x00ff5344, 0xff6eff53, 0xff6eff53,
         0x110000ff, 0x1122ff6e, 0x112233ff},
    };
    memcpy(mem().m_bios + 0x108, c_rom, sizeof(c_rom));
    for (unsigned s = 0; s < 4; s++) {
        mem().write32(0xbf801010, setup(0x0013243f, s));
        for (unsigned i = 0; i < c_count; i++) {
            const uint32_t mask = !(s & 1) ? 0xffffffff : i == 9 ? 0x00ffffff : i == 12 ? 0xff0000ff : 0xffffffff;
            EXPECT_EQ(load(c_accesses[i], 0xbfc00108) & mask, c_expected[s][i]) << s << ' ' << i;
        }
    }
}

// Past the end of the window, no load has an answer.
TEST_F(BusWidths, LoadsFromPastTheROM) {
    for (unsigned s = 0; s < 4; s++) {
        mem().write32(0xbf801010, setup(0x0010243f, s));
        for (const auto& access : c_accesses) {
            for (const bool past : {false, true}) {
                m_emulator->m_cpu->m_busErrorTaken = false;
                load(access, past ? 0xbfc10000 : 0xbfc0fffc);
                EXPECT_EQ(m_emulator->m_cpu->m_busErrorTaken, past) << s << ' ' << (&access - c_accesses);
            }
        }
    }
    m_emulator->m_cpu->m_busErrorTaken = false;
}

TEST_F(BusWidths, LoadsFromTheSPU) {
    static constexpr uint32_t c_expected[4][c_count] = {
        {0x78, 0x78, 0xbc, 0xbc, 0x7878, 0xbcbc, 0x78787878, 0x78223344, 0x78783344, 0x78787844, 0x78787878, 0x78787878,
         0x11787878, 0x1122bcbc, 0x112233bc},
        {0x78, 0x56, 0xbc, 0x1a, 0x5678, 0x1abc, 0x56785678, 0x78223344, 0x56783344, 0x00567844, 0x56785678, 0x56785678,
         0x11000056, 0x11221abc, 0x1122331a},
        {0x78, 0x78, 0xbc, 0xbc, 0x7878, 0xbcbc, 0xbcbc7878, 0x78223344, 0x78783344, 0xbc787844, 0xbcbc7878, 0xbcbc7878,
         0x11bcbc78, 0x1122bcbc, 0x112233bc},
        {0x78, 0x56, 0xbc, 0x1a, 0x5678, 0x1abc, 0x1abc5678, 0x78223344, 0x56783344, 0x00567844, 0x1abc5678, 0x1abc5678,
         0x11000056, 0x11221abc, 0x1122331a},
    };
    mem().write16(0xbf801c08, 0x5678);
    mem().write16(0xbf801c0a, 0x1abc);
    for (unsigned s = 0; s < 4; s++) {
        mem().write32(0xbf801014, setup(0x200931e1, s));
        for (unsigned i = 0; i < c_count; i++) {
            const uint32_t mask = !(s & 1) ? 0xffffffff : i == 9 ? 0x00ffffff : i == 12 ? 0xff0000ff : 0xffffffff;
            EXPECT_EQ(load(c_accesses[i], 0xbf801c08) & mask, c_expected[s][i]) << s << ' ' << i;
        }
    }
}

// AABBCCDDh over 2222h:1111h.
TEST_F(BusWidths, StoresToTheSPU) {
    static constexpr uint32_t c_expected[4][c_count] = {
        {0x2222ffdd, 0x2222ffdd, 0xffdd1111, 0xffdd1111, 0x2222ffcc, 0xffcc1111, 0x2222ffaa, 0x2222ffaa, 0x2222ffaa,
         0x2222ffaa, 0x2222ffaa, 0x2222ffaa, 0x2222ffbb, 0xffcc1111, 0xffdd1111},
        {0x2222ccdd, 0x22221111, 0xccdd1111, 0x22221111, 0x2222ccdd, 0xccdd1111, 0x2222aabb, 0x222200aa, 0x2222aabb,
         0x2222bbcc, 0x2222aabb, 0x2222aabb, 0x2222dd00, 0xccdd1111, 0x22221111},
        {0x2222ffdd, 0x2222ffdd, 0xffdd1111, 0xffdd1111, 0x2222ffcc, 0xffcc1111, 0xffaaffcc, 0x2222ffaa, 0x2222ffaa,
         0xffaaffbb, 0xffaaffcc, 0xffaaffcc, 0xffbbffdd, 0xffcc1111, 0xffdd1111},
        {0x2222ccdd, 0x22221111, 0xccdd1111, 0x22221111, 0x2222ccdd, 0xccdd1111, 0xaabbccdd, 0x222200aa, 0x2222aabb,
         0x2222bbcc, 0xaabbccdd, 0xaabbccdd, 0x2222dd00, 0xccdd1111, 0x22221111},
    };
    for (unsigned s = 0; s < 4; s++) {
        for (unsigned i = 0; i < c_count; i++) {
            mem().write32(0xbf801014, 0x200931e1);
            mem().write32(0xbf801c08, 0x22221111);
            mem().write32(0xbf801014, setup(0x200931e1, s));
            store(c_accesses[i], 0xbf801c08, 0xaabbccdd);
            mem().write32(0xbf801014, 0x200931e1);
            EXPECT_EQ(mem().read32(0xbf801c08), c_expected[s][i]) << s << ' ' << i;
        }
    }
}

// 090E1319h with bank 1 selected and 04h in the interrupt mask: the bank and the mask after it.
TEST_F(BusWidths, StoresToTheCDROM) {
    static constexpr uint16_t c_expected[4][c_count] = {
        {0x1e4, 0x1e4, 0x1f9, 0x1e4, 0x3e4, 0x1f3, 0x1e4, 0x1e4, 0x1e4, 0x1e4, 0x1e4, 0x1e4, 0x1e4, 0x1f3, 0x1e4},
        {0x1e4, 0x1e4, 0x1f9, 0x1e4, 0x1e4, 0x1f9, 0x2e4, 0x1e4, 0x2e4, 0x3e4, 0x2e4, 0x2e4, 0x1e4, 0x1f9, 0x1e4},
        {0x1e4, 0x1e4, 0x1f9, 0x1e4, 0x1e4, 0x1f9, 0x1ee, 0x1e4, 0x2e4, 0x3e4, 0x1ee, 0x1ee, 0x1f3, 0x1f9, 0x1e4},
        {0x1e4, 0x1e4, 0x1f9, 0x1e4, 0x1e4, 0x1f9, 0x1ee, 0x1e4, 0x2e4, 0x3e4, 0x1ee, 0x1ee, 0x1e4, 0x1f9, 0x1e4},
    };
    for (unsigned s = 0; s < 4; s++) {
        for (unsigned i = 0; i < c_count; i++) {
            mem().write32(0xbf801018, 0x00020843);
            mem().write8(0xbf801800, 1);
            mem().write8(0xbf801802, 0x04);
            mem().write32(0xbf801018, setup(0x00020843, s));
            store(c_accesses[i], 0xbf801800, 0x090e1319);
            mem().write32(0xbf801018, 0x00020843);
            const uint32_t bank = mem().read8(0xbf801800) & 3;
            mem().write8(0xbf801800, 0);
            EXPECT_EQ(bank << 8 | mem().read8(0xbf801803), c_expected[s][i]) << s << ' ' << i;
        }
    }
}

// Port 0 gives 18h, or 38h once port 1 was read, and port 3 the mask with ones on top.
TEST_F(BusWidths, LoadsFromTheCDROM) {
    mem().write8(0xbf801800, 1);
    mem().write8(0xbf801802, 0);
    mem().write8(0xbf801800, 0);
    static constexpr uint32_t c_words[4] = {0x18181818, 0xff18ff18, 0xe0000018, 0xff00ff18};
    static constexpr uint32_t c_known[4] = {0xdfdfdfdf, 0xffdfffdf, 0xffffffdf, 0xffffffdf};
    for (unsigned s = 0; s < 4; s++) {
        mem().write32(0xbf801018, setup(0x00020843, s));
        EXPECT_EQ(load({Op::Word, 0}, 0xbf801800) & c_known[s], c_words[s] & c_known[s]) << s;
        EXPECT_EQ(load({Op::Right, 3}, 0xbf801800), (s & 1) ? 0x112233ffu : 0x112233e0u) << s;
        EXPECT_EQ(load({Op::Left, 1}, 0xbf801800) & (c_known[s] << 16 | 0xffff),
                  ((c_words[s] & c_known[s]) << 16) | 0x3344)
            << s;
    }
}
