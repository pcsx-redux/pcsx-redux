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

#include <memory>

#include "core/gpu.h"
#include "core/psxemulator.h"
#include "core/psxhw.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "gtest/gtest.h"
#include "tests/test-system.h"

// When a DMA between RAM and VRAM ends. The expected values are the times nugget's tests/gpu/dma-rates reads on the
// consoles for 64x64 pixels.

namespace {

class GPUDMARates : public ::testing::Test {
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
        m_emulator->m_gpu = PCSX::GPU::getSoft();
        ASSERT_EQ(m_emulator->m_gpu->init(nullptr), 0);
        m_emulator->m_hw->write32(0x1f8010f0, 0x00000800);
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

    // Cycles from the start of a transfer of 64x64 pixels to its end.
    uint64_t transfer(bool toVram, uint32_t blockSize, uint32_t chcr = 0x01000200) {
        auto& gpu = *m_emulator->m_gpu;
        auto& hw = *m_emulator->m_hw;
        for (uint32_t w : {toVram ? 0xa0000000u : 0xc0000000u, 0u, 0x00400040u}) gpu.writeData(w);
        gpu.writeStatus(toVram ? 0x04000002 : 0x04000003);
        hw.write32(0x1f8010a0, 0x10000);
        hw.write32(0x1f8010a4, ((2048 / blockSize) << 16) | blockSize);
        hw.write32(0x1f8010a8, chcr | (toVram ? 1 : 0));
        auto& regs = m_emulator->m_cpu->m_regs;
        constexpr auto event = static_cast<unsigned>(PCSX::Schedule::GPUDMA);
        EXPECT_NE(regs.scheduleMask & (1 << event), 0u);
        const uint64_t cycles = regs.scheduleTargets[event] - regs.cycle;
        PCSX::GPU::gpuInterrupt();
        m_emulator->m_cpu->unschedule(PCSX::Schedule::GPUDMA);
        return cycles;
    }

    PCSX::Tests::TestSystem m_system;
    std::unique_ptr<PCSX::Emulator> m_emulator;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
};

}  // namespace

TEST_F(GPUDMARates, Upload) {
    EXPECT_NEAR(transfer(true, 16), 3485, 100);
    EXPECT_NEAR(transfer(true, 8), 4700, 200);
    EXPECT_NEAR(transfer(true, 4), 7295, 300);
    EXPECT_NEAR(transfer(true, 1), 23320, 400);
}

TEST_F(GPUDMARates, Download) {
    EXPECT_NEAR(transfer(false, 16), 4446, 100);
    EXPECT_NEAR(transfer(false, 8), 4196, 100);
    EXPECT_NEAR(transfer(false, 4), 6833, 600);
    EXPECT_NEAR(transfer(false, 1), 18740, 400);
}

// The words go from high to low addresses, which takes another path through the code and the same time.
TEST_F(GPUDMARates, Backwards) { EXPECT_EQ(transfer(true, 16, 0x01000202), transfer(true, 16)); }
