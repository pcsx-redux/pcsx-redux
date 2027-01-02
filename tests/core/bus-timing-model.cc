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

// The timing model against what nugget's tests read on the consoles: cpu/bus-timing and bus/load-timings for loads and
// stores, and dma/edges (cpu_free_vs_stall) for what the CPU can do while a DMA has the bus.

#include <memory>

#include "core/bus-timing.h"
#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "gtest/gtest.h"
#include "tests/test-system.h"

namespace {

class BusTimingModel : public ::testing::Test {
  protected:
    static constexpr uint32_t c_nop = 0;

    void SetUp() override {
        m_oldSystem = PCSX::g_system;
        m_oldEmulator = PCSX::g_emulator;
        PCSX::g_system = &m_system;
        m_emulator = std::make_unique<PCSX::Emulator>();
        PCSX::g_emulator = m_emulator.get();
        ASSERT_NE(m_emulator->m_mem->init(), -1);
        // As the BIOS leaves them when it starts without a disc.
        setDelay(0x1010, 0x0013243f);
        setDelay(0x1014, 0x200931e1);
        setDelay(0x1018, 0x00020843);
        setDelay(0x1020, 0x00031125);
    }
    void TearDown() override {
        m_emulator->m_mem->shutdown();
        m_emulator.reset();
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
    }
    void setDelay(uint32_t reg, uint32_t value) {
        auto& mem = *m_emulator->m_mem;
        if (reg == 0x1010) mem.writeHardwareRegister<0x1010>(value);
        if (reg == 0x1014) mem.writeHardwareRegister<0x1014>(value);
        if (reg == 0x1018) mem.writeHardwareRegister<0x1018>(value);
        if (reg == 0x1020) mem.writeHardwareRegister<0x1020>(value);
    }
    // All from the i-cache, unless words of the line are missing.
    void run(uint32_t code, unsigned times = 1, uint32_t pc = 0x80010000, uint32_t fillWords = 0) {
        for (unsigned i = 0; i < times; i++) {
            m_cycle = m_timing.step(m_cycle, pc, code, m_gpr, fillWords, 0, *m_emulator->m_mem, false);
        }
    }

    PCSX::BusTiming m_timing;
    uint32_t m_gpr[34] = {};
    uint64_t m_cycle = 1000;

  private:
    PCSX::Tests::TestSystem m_system;
    std::unique_ptr<PCSX::Emulator> m_emulator;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
};

constexpr uint32_t c_rom = 0xbfc00000;
constexpr uint32_t c_spu = 0xbf801c08;
constexpr uint32_t c_cdrom = 0xbf801800;
constexpr uint32_t c_lb = 0x80880000;   // lb    $t0, 0($a0)
constexpr uint32_t c_lh = 0x84880000;   // lh    $t0, 0($a0)
constexpr uint32_t c_lw = 0x8c880000;   // lw    $t0, 0($a0)
constexpr uint32_t c_lbu = 0x90880000;  // lbu   $t0, 0($a0)
constexpr uint32_t c_sh = 0xa4880000;   // sh    $t0, 0($a0)
constexpr uint32_t c_sw = 0xac880000;   // sw    $t0, 0($a0)

// Cycles per access, for many in a row (busDelaySweep).
TEST_F(BusTimingModel, DelayRegisters) {
    static const struct {
        uint32_t address, reg, delay, common, code, cycles;
    } cases[] = {
        {c_rom, 0x1010, 0x0013243f, 0x00031125, c_lw, 27},    {c_rom, 0x1010, 0x0013243f, 0x00031125, c_lh, 15},
        {c_rom, 0x1010, 0x0013243f, 0x00031125, c_lb, 9},     {c_rom, 0x1010, 0x0013243f, 0x0000132c, c_lw, 33},
        {c_rom, 0x1010, 0x0013253f, 0x00031125, c_lw, 44},    {c_rom, 0x1010, 0x0013253f, 0x0003112f, c_lw, 84},
        {c_rom, 0x1010, 0x0013203f, 0x00031125, c_lw, 24},    {c_rom, 0x1010, 0x0013240f, 0x00031125, c_lw, 15},
        {c_rom, 0x1010, 0x001324ff, 0x00031125, c_lw, 75},    {c_rom, 0x1010, 0x0013243f, 0x00031525, c_lb, 11},
        {c_rom, 0x1010, 0x00132c3f, 0x00035125, c_lw, 35},    {c_spu, 0x1014, 0x200931e1, 0x00031125, c_lh, 21},
        {c_spu, 0x1014, 0x200931e1, 0x0000132c, c_lbu, 28},   {c_spu, 0x1014, 0x200931e1, 0x00031125, c_lw, 41},
        {c_spu, 0x1014, 0x200930e1, 0x00031125, c_lw, 36},    {c_spu, 0x1014, 0x200935e1, 0x00031f25, c_lw, 72},
        {c_spu, 0x1014, 0x200931e1, 0x00031125, c_sh, 8},     {c_spu, 0x1014, 0x200931e1, 0x00031125, c_sw, 15},
        {c_spu, 0x1014, 0x200930e1, 0x00031125, c_sw, 7},     {c_spu, 0x1014, 0x200933e1, 0x00031125, c_sw, 20},
        {c_spu, 0x1014, 0x200931ef, 0x00031125, c_sh, 22},    {c_spu, 0x1014, 0x200939e1, 0x00035125, c_sh, 12},
        {c_cdrom, 0x1018, 0x00020843, 0x0000132c, c_lbu, 10}, {c_cdrom, 0x1018, 0x00020943, 0x00031125, c_lbu, 11},
        {c_cdrom, 0x1018, 0x00020943, 0x0000132c, c_lbu, 18},
    };
    for (const auto& c : cases) {
        m_gpr[4] = c.address;
        setDelay(c.reg, c.delay);
        setDelay(0x1020, c.common);
        run(c_nop, 200);
        run(c.code, 16);
        const uint64_t before = m_cycle;
        run(c.code, 32);
        EXPECT_EQ(m_cycle - before, 32 * c.cycles) << std::hex << "address " << c.address << " delay " << c.delay
                                                   << " common " << c.common << " code " << c.code;
    }
}

// An instruction in the load's delay slot only waits for the load if it writes the same register
// (loadInterlockedByTarget, and the ld-*-use1 cases).
TEST_F(BusTimingModel, LoadDelaySlot) {
    static constexpr uint32_t c_reads = 0x01084821;       // addu  $t1, $t0, $t0
    static constexpr uint32_t c_writes = 0x00094080;      // sll   $t0, $t1, 2
    static constexpr uint32_t c_increments = 0x25080001;  // addiu $t0, $t0, 1
    static const struct {
        uint32_t address, code, wait;
    } targets[] = {
        {0xbf801070, c_lw, 2}, {0xa0100000, c_lw, 4}, {c_rom, c_lw, 24},
        {c_rom, c_lbu, 6},     {c_cdrom, c_lbu, 7},   {0xbf801d80, c_lbu, 17},
    };
    for (const auto& target : targets) {
        m_gpr[4] = target.address;
        auto time = [&](uint32_t slot) {
            // At the same place between two refreshes each time.
            run(c_nop, 300);
            run(c_nop, 256 - (m_cycle & 255) + 32);
            const uint64_t before = m_cycle;
            run(target.code);
            run(slot);
            run(c_nop, 48);
            return m_cycle - before;
        };
        const uint64_t alone = time(c_nop);
        EXPECT_EQ(time(c_reads), alone) << std::hex << target.address;
        EXPECT_EQ(time(c_writes), alone + target.wait) << std::hex << target.address;
        EXPECT_EQ(time(c_increments), alone + target.wait) << std::hex << target.address;
    }
}

// Two instructions of the BIOS ROM, fetched without the i-cache, take 25 cycles each (the rom-unc cases).
TEST_F(BusTimingModel, FetchFromROM) {
    const uint64_t before = m_cycle;
    run(c_nop, 2, 0xbfc01000);
    EXPECT_EQ(m_cycle - before, 52u);
}

// A load from the interrupt controller through KSEG1 waits until the SPU stores before it have left the CPU's bus. The
// last of them leaves when the SPU is done with the one before, less its recovery.
TEST_F(BusTimingModel, LoadBehindStores) {
    auto time = [&](uint32_t common, unsigned stores) {
        setDelay(0x1020, common);
        run(c_nop, 300);
        const uint64_t before = m_cycle;
        m_gpr[4] = c_spu;
        run(c_sh, stores);
        m_gpr[4] = 0xbf801070;
        run(c_lw);
        run(c_nop, 48);
        return m_cycle - before;
    };
    EXPECT_EQ(time(0x0003112c, 3), time(0x00031125, 3) + 7);
    EXPECT_EQ(time(0x0003112c, 4), time(0x00031125, 4) + 14);
    EXPECT_EQ(time(0x00031125, 3), time(0x00031120, 3) + 4);
    EXPECT_EQ(time(0x00031125, 4), time(0x00031120, 4) + 8);
}

// The recovery behind an SPU store holds up a load from the SPU and not one from the CD-ROM controller.
TEST_F(BusTimingModel, RecoveryBeforeALoad) {
    auto time = [&](uint32_t address, uint32_t common) {
        setDelay(0x1020, common);
        run(c_nop, 200);
        const uint64_t before = m_cycle;
        m_gpr[4] = c_spu;
        run(c_sh);
        m_gpr[4] = address;
        run(c_lbu);
        run(c_nop, 64);
        return m_cycle - before;
    };
    EXPECT_EQ(time(c_cdrom, 0x0003112c), time(c_cdrom, 0x00031125));
    EXPECT_EQ(time(c_spu, 0x0003112c), time(c_spu, 0x00031125) + 7);
}

class BusTimingDMA : public BusTimingModel {
  protected:
    static constexpr uint32_t c_length = 4000;
    static constexpr uint32_t c_add = 0x01294821;        // addu  $t1, $t1, $t1
    static constexpr uint32_t c_load = 0x8c880000;       // lw    $t0, 0($a0)
    static constexpr uint32_t c_useLoaded = 0x01084821;  // addu  $t1, $t0, $t0
    static constexpr uint32_t c_store = 0xac880000;      // sw    $t0, 0($a0)
    static constexpr uint32_t c_startDMA = 0xaca80000;   // sw    $t0, 0($a1)

    void SetUp() override {
        BusTimingModel::SetUp();
        m_gpr[4] = 0x80020000;
        m_gpr[5] = 0x1f8010e8;
        run(c_startDMA);
        m_timing.startDMA(c_length);
        m_started = m_cycle;
    }
    uint64_t elapsed() const { return m_cycle - m_started; }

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
    run(c_add, 1, 0x80010010, 4);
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
