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

// A completion that an SPU DMA write scheduled belongs to that transfer. Software that clears CHCR
// bit 24 and starts a sync-1 transfer the SPU is not asking for yet leaves the new one waiting, busy;
// the old completion must not end it when its cycle comes.

#include <cstdint>
#include <memory>
#include <string>

#include "core/arguments.h"
#include "core/commandline.h"
#include "core/psxdma.h"
#include "core/psxemulator.h"
#include "core/psxhw.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "spu/interface.h"

namespace {

const char* const c_argv[] = {"pcsx-redux", "-testmode"};

class TestSystem final : public PCSX::System {
  public:
    TestSystem() : m_commandLine(2, c_argv), m_args(m_commandLine) {}
    void softReset() override {}
    void hardReset() override {}
    void biosPutc(int) override {}
    const PCSX::Arguments& getArgs() const override { return m_args; }
    void printf(std::string&&) override {}
    void log(PCSX::LogClass, std::string&&) override {}
    void message(std::string&&) override {}
    void luaMessage(const std::string&, bool) override {}
    void update(bool) override {}
    void close() override {}
    void purgeAllEvents() override {}
    void testQuit(int) override {}

  private:
    PCSX::CommandLine m_commandLine;
    PCSX::Arguments m_args;
};

constexpr uint32_t c_chcr = 0x1f8010c8;
constexpr uint32_t c_dicr = 0x1f8010f4;
constexpr uint32_t c_spucnt = 0x1f801daa;
constexpr uint32_t c_busy = 0x01000000;
constexpr uint32_t c_write = 0x01000201;  // sync 1, RAM to sound RAM
constexpr uint32_t c_dma4Flag = 1u << 28;
// 607 blocks of 16 words keep CHCR busy 150 + 606 * 1109 cycles.
constexpr uint32_t c_blocks = 607;
constexpr uint64_t c_oldCompletion = 150 + (c_blocks - 1) * 1109;

class SPUDMAStale : public ::testing::Test {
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
        m_emulator->m_cpu->m_regs.cycle = 0;
        m_spu = static_cast<PCSX::SPU::impl*>(m_emulator->m_spu.get());
        m_spu->init();
        ASSERT_TRUE(m_spu->openSynchronous());
        m_hw = m_emulator->m_hw.get();
        m_hw->write32(0x1f8010f0, 0x00080000);  // DPCR: DMA4 enabled
        m_hw->write32(c_dicr, 0x00800000 | (1u << 20));
    }
    void TearDown() override {
        if (m_emulator) {
            if (m_spu) m_spu->close();
            if (m_emulator->m_cpu) m_emulator->m_cpu->psxShutdown();
            m_emulator->m_mem->shutdown();
            m_emulator.reset();
        }
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
    }

    // Moves the clock and runs a due SPUDMA completion, as R3000Acpu::branchTestEvents does.
    void runTo(uint64_t cycle) {
        auto& cpu = *m_emulator->m_cpu;
        cpu.m_regs.cycle = cycle;
        if (cpu.isScheduled(PCSX::Schedule::SPUDMA) &&
            cpu.m_regs.scheduleTargets[static_cast<unsigned>(PCSX::Schedule::SPUDMA)] <= cycle) {
            cpu.unschedule(PCSX::Schedule::SPUDMA);
            spuInterrupt();
        }
    }
    void start(uint32_t blocks) {
        m_hw->write32(0x1f8010c0, 0x00010000);
        m_hw->write32(0x1f8010c4, (blocks << 16) | 0x10);
        m_hw->write32(c_chcr, c_write);
    }
    uint32_t chcr() { return m_hw->read32(c_chcr); }
    uint32_t dicr() { return m_hw->read32(c_dicr); }

    TestSystem m_system;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
    std::unique_ptr<PCSX::Emulator> m_emulator;
    PCSX::SPU::impl* m_spu = nullptr;
    PCSX::HW* m_hw = nullptr;
};

}  // namespace

TEST_F(SPUDMAStale, ClearedWriteDoesNotEndTheNextTransfer) {
    m_hw->write16(c_spucnt, 0x8020);  // DMA write: the SPU asks
    start(c_blocks);
    EXPECT_TRUE(chcr() & c_busy);

    runTo(5000);
    m_hw->write32(c_chcr, 0);
    m_hw->write16(c_spucnt, 0x0000);  // stop: the SPU does not ask
    start(4);
    EXPECT_TRUE(chcr() & c_busy);
    EXPECT_TRUE(m_spu->getDMAWaiting());

    runTo(c_oldCompletion + 1000);
    EXPECT_TRUE(chcr() & c_busy);
    EXPECT_TRUE(m_spu->getDMAWaiting());
    EXPECT_FALSE(dicr() & c_dma4Flag);

    // Asked for, the waiting transfer moves its 4 blocks and completes on its own schedule.
    m_hw->write16(c_spucnt, 0x8020);
    EXPECT_FALSE(m_spu->getDMAWaiting());
    EXPECT_TRUE(chcr() & c_busy);
    // Up to 200 cycles more or less, by where in a sample it starts.
    runTo(c_oldCompletion + 1000 + 150 + 3 * 1109 + 200);
    EXPECT_FALSE(chcr() & c_busy);
    EXPECT_TRUE(dicr() & c_dma4Flag);
}

TEST_F(SPUDMAStale, RestartedChannelDropsTheOldCompletion) {
    m_hw->write16(c_spucnt, 0x8020);
    start(c_blocks);
    runTo(5000);
    // A new start without clearing bit 24 first.
    m_hw->write16(c_spucnt, 0x0000);
    start(4);
    EXPECT_TRUE(m_spu->getDMAWaiting());

    runTo(c_oldCompletion + 1000);
    EXPECT_TRUE(chcr() & c_busy);
    EXPECT_TRUE(m_spu->getDMAWaiting());
    EXPECT_FALSE(dicr() & c_dma4Flag);
}
