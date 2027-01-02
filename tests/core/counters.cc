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

namespace {

class Interlace : public RootCounters {
  protected:
    static constexpr uint32_t kNever = 2000;

    void range(uint32_t y1, uint32_t y2) { m_emulator->m_gpu->writeStatus(0x07000000 | y1 | (y2 << 10)); }
    bool vblankIrq() {
        const uint32_t istat = m_emulator->m_mem->readHardwareRegister<Memory::ISTAT>();
        m_emulator->m_mem->writeHardwareRegister<Memory::ISTAT>(istat & ~1);
        return istat & 1;
    }
    // Lines to the next vblank IRQ.
    uint32_t toIrq() {
        vblankIrq();
        uint32_t line = m_counters->scanline();
        for (uint32_t lines = 0; lines < kNever;) {
            step(100);
            if (m_counters->scanline() != line) {
                line = m_counters->scanline();
                lines++;
            }
            if (vblankIrq()) return lines;
        }
        return kNever;
    }
    // A reset makes the field flag "long", and interlace comes on at a quarter of a line of the second frame after it.
    void switchAt(uint32_t mode, uint32_t quarter, bool longField) {
        m_emulator->m_gpu->writeStatus(0);
        m_emulator->m_gpu->writeStatus(0x08000000 | mode);
        if (!longField) {
            m_emulator->m_gpu->writeStatus(0x08000024 | mode);
            toLine(5);
            toLine(4);
            m_emulator->m_gpu->writeStatus(0x08000000 | mode);
        }
        ASSERT_EQ(m_emulator->m_gpu->m_fieldFlag, longField);
        toLine(0);
        toLine(quarter / 4);
        step((quarter % 4) * 538 + 20);
        m_emulator->m_gpu->writeStatus(0x08000024 | mode);
        m_line = m_counters->scanline();
    }
    uint32_t m_line = 0;
};

}  // namespace

// The extra line of the long field has no Y2 to match.
TEST_F(Interlace, NoVblankOnTheExtraLine) {
    for (const bool pal : {false, true}) {
        const uint32_t last = pal ? 311 : 261;
        m_emulator->m_gpu->writeStatus(pal ? 0x0800002c : 0x08000024);
        range(16, last);
        toIrq();
        const uint32_t first = toIrq(), second = toIrq();
        EXPECT_EQ(first + second, 2 * last + 3) << pal;
        EXPECT_EQ(std::max(first, second), last + 2) << pal;
        range(16, last + 1);
        toLine(20);
        EXPECT_EQ(toIrq(), kNever) << pal;
    }
}

// Where the frame that interlace is switched on in ends, with both states of the field flag.
TEST_F(Interlace, SwitchedOnNearTheEndOfAFrame) {
    struct {
        bool pal, longField;
        uint32_t quarter;
        uint32_t lines;  // In the frame
    } const cases[] = {
        {false, true, 4 * 250, 263},      {false, true, 4 * 261 + 1, 263},  {false, true, 4 * 261 + 3, 1024},
        {false, true, 4 * 262 + 1, 263},  {false, false, 4 * 260 + 3, 262}, {false, false, 4 * 261 + 1, 1024},
        {false, false, 4 * 261 + 3, 263}, {false, false, 4 * 262 + 1, 263}, {true, true, 4 * 311 + 1, 313},
        {true, true, 4 * 311 + 3, 1024},  {true, true, 4 * 312 + 3, 1024},  {true, true, 4 * 313 + 1, 314},
        {true, false, 4 * 310 + 3, 312},  {true, false, 4 * 311 + 1, 1024}, {true, false, 4 * 312 + 1, 1024},
        {true, false, 4 * 312 + 3, 314},
    };
    for (const auto& c : cases) {
        switchAt(c.pal ? 8 : 0, c.quarter, c.longField);
        uint32_t line = m_line;
        if (line + 1 < c.lines) toLine(c.lines - 1);
        line = m_counters->scanline();
        while (m_counters->scanline() == line) step(8);
        EXPECT_EQ(m_counters->scanline(), 0u) << c.pal << c.longField << " at " << c.quarter;
        // A frame that ended as an interlaced one has toggled the flag.
        const bool toggled = c.lines == (c.pal ? 312u : 262u) + (c.longField ? 1 : 0) && (c.quarter / 4 < c.lines - 1);
        EXPECT_EQ(m_emulator->m_gpu->m_fieldFlag, c.longField != toggled)
            << c.pal << c.longField << " at " << c.quarter;
    }
}

// Interlace off at a quarter of a line of a frame with a known field: the frame has the progressive length, and the
// flag holds its type, or the next one's.
TEST_F(Interlace, SwitchedOffNearTheEndOfAFrame) {
    struct {
        bool pal, longField;
        uint32_t quarter;
        bool held;
    } const cases[] = {
        {false, true, 4 * 250, true},      {false, true, 4 * 261 + 1, true},   {false, true, 4 * 261 + 3, false},
        {false, true, 4 * 262 + 1, false}, {false, false, 4 * 261 + 1, false}, {false, false, 4 * 261 + 3, true},
        {true, true, 4 * 311 + 1, true},   {true, true, 4 * 311 + 3, false},   {true, true, 4 * 312 + 1, false},
        {true, false, 4 * 311 + 1, false}, {true, false, 4 * 311 + 3, true},
    };
    for (const auto& c : cases) {
        const uint32_t mode = c.pal ? 8 : 0;
        for (const bool onAgain : {false, true}) {
            m_emulator->m_gpu->writeStatus(0);
            m_emulator->m_gpu->writeStatus(0x08000024 | mode);
            toLine(5);
            if (!c.longField) toLine(4);
            ASSERT_EQ(m_emulator->m_gpu->m_fieldFlag, c.longField);
            toLine(c.quarter / 4);
            step((c.quarter % 4) * 538 + 20);
            m_emulator->m_gpu->writeStatus(0x08000000 | mode);
            EXPECT_EQ(m_emulator->m_gpu->m_fieldFlag, c.held) << c.pal << c.longField << " at " << c.quarter;
            // On again right after: the windows are the ones of the flag held now.
            const uint32_t from = c.pal ? (c.held ? 4 * 311 + 2 : 4 * 311) : (c.held ? 4 * 261 + 2 : 4 * 261);
            const uint32_t to = c.pal ? (c.held ? 4 * 313 : 4 * 312 + 2) : (c.held ? 4 * 262 : 4 * 261 + 2);
            uint32_t lines = c.pal ? 314 : 263;
            if (onAgain) {
                m_emulator->m_gpu->writeStatus(0x08000024 | mode);
                if ((c.quarter >= from) && (c.quarter < to)) lines = 1024;
                if (c.quarter < from) lines = (c.pal ? 312 : 262) + (c.held ? 1 : 0);
            }
            const uint32_t now = m_counters->scanline();
            if (now != lines - 1) toLine(lines - 1);
            while (m_counters->scanline() == lines - 1) step(8);
            EXPECT_EQ(m_counters->scanline(), 0u) << c.pal << c.longField << onAgain << " at " << c.quarter;
        }
    }
}

// Up to 1023, a Y2 past the end of the frame raises the IRQ on such a frame, before a save state or after it.
TEST_F(Interlace, VblankOnTheLinesOfAMissedEnd) {
    switchAt(0, 4 * 261 + 3, true);
    range(980, 1000);
    toLine(700);
    ASSERT_TRUE(SaveStates::load(SaveStates::save()));
    EXPECT_EQ(toIrq(), 300u);
    range(16, 256);
    EXPECT_EQ(toIrq(), 24u + 256u);
}
