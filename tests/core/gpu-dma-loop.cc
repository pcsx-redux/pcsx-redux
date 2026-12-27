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

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>

#include "core/gpu.h"
#include "core/psxcounters.h"
#include "core/psxemulator.h"
#include "core/psxhw.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/sstate.h"
#include "gtest/gtest.h"
#include "tests/test-system.h"

// A linked-list DMA2 that goes round keeps the channel busy, and each node is read from RAM when it is sent, until a
// link ends the list or software stops the channel. A list that ends is sent as it was when it started.

namespace {

constexpr uint32_t A = 0x1000, B = 0x2000, C = 0x3000, D = 0x4000;
constexpr uint32_t c_end = 0xffffff;
constexpr uint32_t c_long = 0x10000;  // an ordering table of 1024 entries

class GPUDMALoop : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldSystem = PCSX::g_system;
        m_oldEmulator = PCSX::g_emulator;
        PCSX::g_system = &m_system;
        m_emulator = std::make_unique<PCSX::Emulator>();
        PCSX::g_emulator = m_emulator.get();
        m_emulator->settings.get<PCSX::Emulator::SettingDynarec>().value = false;
        ASSERT_NE(m_emulator->m_mem->init(), -1);
        ASSERT_TRUE(PCSX::R3000Acpu::psxInit());
        memset(&m_emulator->m_cpu->m_regs, 0, sizeof(m_emulator->m_cpu->m_regs));
        m_emulator->m_gpu = PCSX::GPU::getSoft();
        ASSERT_EQ(m_emulator->m_gpu->init(nullptr), 0);
        m_emulator->m_counters->init();
        m_hw = m_emulator->m_hw.get();
        m_hw->write32(0x1f801060, 0xb88);       // 2MB of RAM
        m_hw->write32(0x1f8010f0, 0x00000800);  // DPCR: channel 2 enabled
        m_hw->write32(0x1f8010f4, 0x00840000);  // DICR: flag for channel 2
        m_hw->write32(0x1f801814, 0x04000002);  // GP1(04h): the GPU takes DMA
    }
    void TearDown() override {
        if (m_emulator) {
            if (m_emulator->m_gpu) m_emulator->m_gpu->shutdown();
            if (m_emulator->m_cpu) m_emulator->m_cpu->psxShutdown();
            m_emulator->m_mem->shutdown();
            m_emulator.reset();
        }
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
    }

    void put(uint32_t at, uint32_t value) { memcpy(m_emulator->m_mem->m_wram + at, &value, 4); }
    // One word: GP0(E1h) with this texture page, which page() then reads from GPUSTAT.
    void node(uint32_t at, uint32_t next, uint32_t page) {
        put(at, 0x01000000 | next);
        put(at + 4, 0xe1000400 | page);
    }
    void orderingTable(uint32_t next) {
        for (uint32_t i = 0; i < 1024; i++) put(c_long + i * 4, i < 1023 ? c_long + i * 4 + 4 : next);
    }
    void start(uint32_t at) {
        m_hw->write32(0x1f8010a0, at);
        m_hw->write32(0x1f8010a4, 0);
        m_hw->write32(0x1f8010a8, 0x01000401);
    }
    // True if MADR moved meanwhile.
    bool run(uint32_t cycles) {
        const uint32_t before = madr();
        bool moved = false;
        while (cycles--) {
            m_emulator->m_cpu->m_regs.cycle++;
            m_emulator->m_cpu->branchTest();
            moved |= madr() != before;
        }
        return moved;
    }
    uint32_t madr() { return m_hw->read32(0x1f8010a0) & 0xffffff; }
    bool busy() { return m_hw->read32(0x1f8010a8) & 0x01000000; }
    bool flag() { return m_hw->read32(0x1f8010f4) & 0x04000000; }
    bool busError() { return m_hw->read32(0x1f8010f4) & 0x00008000; }
    uint32_t page() { return m_hw->read32(0x1f801814) & 15; }
    bool maskBit() { return m_hw->read32(0x1f801814) & 0x800; }

    PCSX::Tests::TestSystem m_system;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
    std::unique_ptr<PCSX::Emulator> m_emulator;
    PCSX::HW* m_hw = nullptr;
};

}  // namespace

TEST_F(GPUDMALoop, LeftThroughAnEditedLink) {
    node(A, B, 1);
    node(B, A, 2);
    // Before the loop, a table and a node with GP0(E6h): GPUSTAT bit 11.
    put(D, 0x01000000 | A);
    put(D + 4, 0xe6000001);
    orderingTable(D);
    start(c_long);
    run(20000);
    EXPECT_TRUE(maskBit());
    EXPECT_TRUE(run(20000));
    EXPECT_TRUE(busy());
    EXPECT_FALSE(flag());
    node(C, c_end, 9);
    put(B, 0x01000000 | C);
    run(2000);
    EXPECT_FALSE(busy());
    EXPECT_TRUE(flag());
    EXPECT_EQ(page(), 9u);
    EXPECT_EQ(madr(), c_end);
}

TEST_F(GPUDMALoop, StoppedByClearingBit24) {
    node(A, B, 1);
    node(B, A, 2);
    start(A);
    run(2000);
    EXPECT_TRUE(busy());
    m_hw->write32(0x1f8010a8, 0x00000401);
    EXPECT_FALSE(run(2000));
    EXPECT_FALSE(busy());
    EXPECT_FALSE(flag());
    // The next list takes its own time.
    start(A);
    run(2000);
    m_hw->write32(0x1f8010a8, 0x00000401);
    node(C, c_end, 3);
    orderingTable(C);
    start(c_long);
    run(500);
    EXPECT_TRUE(busy());
    EXPECT_FALSE(flag());
    run(2000);
    EXPECT_FALSE(busy());
    EXPECT_TRUE(flag());
    EXPECT_EQ(page(), 3u);
}

TEST_F(GPUDMALoop, GoesOnAfterLoadingAState) {
    node(A, B, 1);
    node(B, A, 2);
    node(C, D, 5);
    node(D, C, 6);
    start(A);
    run(2000);
    const uint32_t at = madr();
    const std::string state = PCSX::SaveStates::save();
    m_hw->write32(0x1f8010a8, 0x00000401);
    start(C);
    run(2000);
    ASSERT_TRUE(PCSX::SaveStates::load(state));
    EXPECT_TRUE(busy());
    EXPECT_EQ(madr(), at);
    EXPECT_TRUE(run(2000));
    EXPECT_TRUE(busy());
    node(A, c_end, 3);
    run(2000);
    EXPECT_FALSE(busy());
    EXPECT_TRUE(flag());
    EXPECT_EQ(page(), 3u);
}

// Any link with bit 23 set ends a list, and all but FFFFFFh are a bus error.
TEST_F(GPUDMALoop, LeftThroughABadLink) {
    node(A, B, 1);
    node(B, A, 2);
    start(A);
    run(2000);
    EXPECT_TRUE(busy());
    EXPECT_FALSE(busError());
    node(A, 0x800000, 5);
    run(2000);
    EXPECT_FALSE(busy());
    EXPECT_EQ(page(), 5u);
    EXPECT_EQ(madr(), 0x800000u);
    EXPECT_TRUE(busError());
}

TEST_F(GPUDMALoop, LeftThroughFFFFFF) {
    node(A, B, 1);
    node(B, A, 2);
    start(A);
    run(2000);
    EXPECT_TRUE(busy());
    node(A, c_end, 5);
    run(2000);
    EXPECT_FALSE(busy());
    EXPECT_EQ(page(), 5u);
    EXPECT_EQ(madr(), c_end);
    EXPECT_FALSE(busError());
}

// A link into the memory sanitizer's range doesn't fit in 24 bits. The header has a marker instead.
TEST_F(GPUDMALoop, LinkedThroughTheMsanChainMarker) {
    auto& mem = *m_emulator->m_mem;
    mem.initMsan(false);
    const uint32_t a = mem.msanAlloc(8), b = mem.msanAlloc(8);
    auto msanNode = [&](uint32_t at, uint32_t next, uint32_t page) {
        const uint32_t words[2] = {mem.msanSetChainPtr(at, next, 1), 0xe1000400 | page};
        ASSERT_TRUE(mem.msanValidateWrite<4>(at));
        ASSERT_TRUE(mem.msanValidateWrite<4>(at + 4));
        memcpy(mem.m_msanRAM + (at - PCSX::Memory::c_msanStart), words, sizeof(words));
    };
    msanNode(a, b, 1);
    msanNode(b, a, 2);
    start(a);
    run(2000);
    EXPECT_TRUE(busy());
    msanNode(a, c_end, 4);
    run(2000);
    EXPECT_FALSE(busy());
    EXPECT_TRUE(flag());
    EXPECT_EQ(page(), 4u);
}

// The BIOS reuses the packets of its boot logo's list soon after it has started it, the length before the link.
TEST_F(GPUDMALoop, AListThatEndsIsSentAsItWas) {
    node(A, B, 1);
    node(B, c_end, 3);
    orderingTable(A);
    start(c_long);
    put(A, 0x06000000);
    run(500);
    EXPECT_TRUE(busy());
    run(2000);
    EXPECT_FALSE(busy());
    EXPECT_TRUE(flag());
    EXPECT_FALSE(busError());
    EXPECT_EQ(page(), 3u);
    EXPECT_EQ(madr(), c_end);
}
