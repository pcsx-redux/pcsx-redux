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

// Root counters 0 and 1 against the scanline: their gates, the dotclock, and lines without an hblank.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>

#include "core/gpu.h"
#include "core/psxcounters.h"
#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/sstate.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "spu/interface.h"
#include "tests/test-system.h"

namespace {

using namespace PCSX;

class RootCounters : public ::testing::Test {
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
        m_counters = m_emulator->m_counters.get();
        m_counters->init();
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

    void step(uint32_t cycles) {
        auto& regs = m_emulator->m_cpu->m_regs;
        regs.cycle += cycles;
        regs.previousCycles = regs.cycle;  // Nothing to wait for
        m_counters->update();
    }
    void toLine(uint32_t line) {
        for (unsigned i = 0; (i < 2000000) && (m_counters->scanline() != line); i++) step(8);
        ASSERT_EQ(m_counters->scanline(), line);
    }

    Tests::TestSystem m_system;
    System* m_oldSystem = nullptr;
    Emulator* m_oldEmulator = nullptr;
    std::unique_ptr<Emulator> m_emulator;
    SPU::impl* m_spu = nullptr;
    Counters* m_counters = nullptr;
};

}  // namespace

// 538 cycles of hblank are 106 dots with 320 pixels in a line, and twice that with 640.
TEST_F(RootCounters, HblankGateFollowsTheDotclock) {
    const auto dots = [this]() {
        uint32_t most = 0;
        for (unsigned i = 0; i < 1200; i++) {
            step(4);
            most = std::max(most, m_counters->readCounter(0));
        }
        return most;
    };
    m_emulator->m_gpu->writeStatus(0x08000001);
    m_counters->writeMode(0, 0x0105);
    dots();
    EXPECT_NEAR(dots(), 106, 3);
    m_emulator->m_gpu->writeStatus(0x08000003);
    dots();
    EXPECT_NEAR(dots(), 212, 4);
}

// Written in the middle of a line in vblank, counter 1 stands still up to the end of vblank, at line 16. It
// ticks at the hblank after that.
TEST_F(RootCounters, VblankGateOnHblanksStartsAtALine) {
    toLine(8);
    step(1000);
    m_counters->writeMode(1, 0x0101);
    uint32_t line = 8;
    for (unsigned since = 1000; line < 20; since += 8) {
        step(8);
        if (m_counters->scanline() != line) {
            line = m_counters->scanline();
            since = 0;
        }
        // The hblank clock can be one cycle ahead of the hblank.
        if (since > 2140) continue;
        ASSERT_EQ(m_counters->readCounter(1), line < 16 ? 0 : line - 16) << "line " << line << " + " << since;
    }
}

// With X1 = X2 there are no hblanks to count, before a save state or after it.
TEST_F(RootCounters, NoHblanksAfterALoad) {
    m_counters->writeMode(1, 0x0100);
    toLine(5);
    m_emulator->m_gpu->writeStatus(0x06400400);
    toLine(8);
    const uint32_t count = m_counters->readCounter(1);
    ASSERT_GT(count, 0u);
    toLine(10);
    ASSERT_EQ(m_counters->readCounter(1), count);
    ASSERT_TRUE(SaveStates::load(SaveStates::save()));
    toLine(13);
    EXPECT_EQ(m_counters->readCounter(1), count);
}
