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

#include "core/bus-timing.h"

#include "gtest/gtest.h"

// What the CPU can do while a DMA has the bus, as nugget's tests/dma/edges times it on the consoles
// (cpu_free_vs_stall).

namespace {

class BusTimingDMA : public ::testing::Test {
  protected:
    static constexpr uint32_t c_length = 4000;
    static constexpr uint32_t c_add = 0x01294821;        // addu  $t1, $t1, $t1
    static constexpr uint32_t c_load = 0x8c880000;       // lw    $t0, 0($a0)
    static constexpr uint32_t c_useLoaded = 0x01084821;  // addu  $t1, $t0, $t0
    static constexpr uint32_t c_store = 0xac880000;      // sw    $t0, 0($a0)
    static constexpr uint32_t c_startDMA = 0xaca80000;   // sw    $t0, 0($a1)

    void SetUp() override {
        m_gpr[4] = 0x80020000;
        m_gpr[5] = 0x1f8010e8;
        run(c_startDMA);
        m_timing.startDMA(c_length);
        m_started = m_cycle;
    }
    // All from the i-cache.
    void run(uint32_t code, unsigned times = 1) {
        for (unsigned i = 0; i < times; i++) m_cycle = m_timing.step(m_cycle, 0x80010000, code, m_gpr, 0, 0, nullptr);
    }
    uint64_t elapsed() const { return m_cycle - m_started; }

    PCSX::BusTiming m_timing;
    uint32_t m_gpr[34] = {};
    uint64_t m_cycle = 1000;
    uint64_t m_started;
};

TEST_F(BusTimingDMA, CachedCodeRunsOn) {
    run(c_add, 100);
    EXPECT_EQ(elapsed(), 100u);
}

TEST_F(BusTimingDMA, OnlyTheUseOfALoadWaits) {
    run(c_load);
    run(c_add, 100);
    EXPECT_LT(elapsed(), 110u);
    run(c_useLoaded);
    EXPECT_GE(elapsed(), c_length);
    EXPECT_LT(elapsed(), c_length + 20);
}

TEST_F(BusTimingDMA, FourStoresFitTheQueue) {
    run(c_store, 4);
    EXPECT_LT(elapsed(), 10u);
    run(c_store);
    EXPECT_GE(elapsed(), c_length);
    EXPECT_LT(elapsed(), c_length + 20);
}

TEST_F(BusTimingDMA, AMissWaits) {
    m_cycle = m_timing.step(m_cycle, 0x80010010, c_add, m_gpr, 4, 0, nullptr);
    EXPECT_GE(elapsed(), c_length);
    EXPECT_LT(elapsed(), c_length + 20);
}

TEST_F(BusTimingDMA, ItEnds) {
    run(c_add, c_length + 20);
    const uint64_t before = elapsed();
    run(c_load);
    run(c_add);
    run(c_useLoaded);
    EXPECT_LT(elapsed() - before, 20u);
}

}  // namespace
