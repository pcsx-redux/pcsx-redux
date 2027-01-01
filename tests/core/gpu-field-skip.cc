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

// GPU drawing time bills only the rows a 480i field skip leaves drawn.

#include <string.h>

#include <algorithm>
#include <memory>

#include "core/gpu.h"
#include "core/psxemulator.h"
#include "core/psxhw.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "gtest/gtest.h"
#include "tests/test-system.h"

namespace {

uint32_t bruteForce(int y0, int y1, int skipParity) {
    uint32_t n = 0;
    for (int y = y0; y < y1; y++) {
        if ((skipParity < 0) || (((y & 1) ^ skipParity) != 0)) n++;
    }
    return n;
}

class GpuFieldSkipCost : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldSystem = PCSX::g_system;
        m_oldEmulator = PCSX::g_emulator;
        PCSX::g_system = &m_system;
        m_emulator = std::make_unique<PCSX::Emulator>();
        PCSX::g_emulator = m_emulator.get();
        m_emulator->settings.get<PCSX::Emulator::SettingDynarec>().value = false;
        m_emulator->settings.get<PCSX::Emulator::SettingGpuDrawTiming>().value = true;
        ASSERT_NE(m_emulator->m_mem->init(), -1);
        ASSERT_TRUE(PCSX::R3000Acpu::psxInit());
        memset(&m_emulator->m_cpu->m_regs, 0, sizeof(m_emulator->m_cpu->m_regs));
        m_emulator->m_gpu = PCSX::GPU::getSoft();
        ASSERT_EQ(m_emulator->m_gpu->init(nullptr), 0);
        auto& gpu = *m_emulator->m_gpu;
        gpu.m_fieldOverride = 0;
        gpu.writeStatus(0x08000027);
        for (uint32_t w : {0xe3000000u, 0xe4000000u | (511 << 10) | 1023, 0xe5000000u}) gpu.writeData(w);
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

    // Cycles a flat quad 512 pixels wide keeps the GPU busy, GP0(E1h).10 clear or set.
    uint32_t quad(uint32_t y, uint32_t h, bool everyRow = false) {
        auto& gpu = *m_emulator->m_gpu;
        gpu.writeData(everyRow ? 0xe1000400 : 0xe1000000);
        for (uint32_t w : {0x28203040u, y << 16, (y << 16) | 512, (y + h) << 16, ((y + h) << 16) | 512})
            gpu.writeData(w);
        auto& cycle = m_emulator->m_cpu->m_regs.cycle;
        const auto start = cycle;
        while (((gpu.readStatusFromBus() & 0x04000000) == 0) && ((cycle - start) < 100000)) cycle++;
        return cycle - start;
    }

    PCSX::Tests::TestSystem m_system;
    std::unique_ptr<PCSX::Emulator> m_emulator;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
};

}  // namespace

TEST(GpuFieldSkip, DrawnRowsMatchesTheRowSkipPredicate) {
    for (int skip = -1; skip <= 1; skip++) {
        for (int y0 = -5; y0 <= 6; y0++) {
            for (int y1 = y0 - 2; y1 <= y0 + 7; y1++) {
                EXPECT_EQ(PCSX::GPU::drawnRows(y0, y1, skip), bruteForce(y0, y1, skip))
                    << "y0=" << y0 << " y1=" << y1 << " skip=" << skip;
            }
        }
    }
}

TEST(GpuFieldSkip, OneRowOnTheSkippedParityCostsNoRows) {
    EXPECT_EQ(PCSX::GPU::drawnRows(100, 101, 0), 0u);
    EXPECT_EQ(PCSX::GPU::drawnRows(100, 101, 1), 1u);
    EXPECT_EQ(PCSX::GPU::drawnRows(0, 480, 0), 240u);
}

// nugget's timing harness in 480i. The row of the bottom vertices is not drawn, so it costs nothing.
TEST_F(GpuFieldSkipCost, AQuadPaysForTheRowsItDraws) {
    const uint32_t a = quad(100, 1), b = quad(101, 1);
    EXPECT_LT(std::min(a, b), 100u);
    EXPECT_GT(std::max(a, b), 300u);
    EXPECT_EQ(quad(100, 16), quad(101, 16));
    EXPECT_NEAR(quad(100, 16), quad(100, 16, true) / 2, 60);
}
