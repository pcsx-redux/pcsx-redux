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

// Values the guest picks freely must not take the host down.

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>

#include "core/arguments.h"
#include "core/commandline.h"
#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/system.h"
#include "gtest/gtest.h"

namespace {

using namespace PCSX;

const char* const c_argv[] = {"pcsx-redux", "-testmode"};

class TestSystem final : public System {
  public:
    TestSystem() : m_commandLine(2, c_argv), m_args(m_commandLine) {}
    void softReset() override {}
    void hardReset() override {}
    void biosPutc(int) override {}
    const Arguments& getArgs() const override { return m_args; }
    void printf(std::string&&) override {}
    void log(LogClass, std::string&&) override {}
    void message(std::string&&) override {}
    void luaMessage(const std::string&, bool) override {}
    void update(bool) override {}
    void close() override {}
    void purgeAllEvents() override {}
    void testQuit(int) override {}

  private:
    CommandLine m_commandLine;
    Arguments m_args;
};

class GuestValues : public ::testing::Test {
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
    }
    void TearDown() override {
        if (m_emulator) {
            m_emulator->m_cpu->psxShutdown();
            m_emulator->m_mem->shutdown();
            m_emulator.reset();
        }
        g_emulator = m_oldEmulator;
        g_system = m_oldSystem;
    }

    TestSystem m_system;
    System* m_oldSystem = nullptr;
    Emulator* m_oldEmulator = nullptr;
    std::unique_ptr<Emulator> m_emulator;
};

}  // namespace

// The red zone and the rounding used to wrap a huge size around to a small one.
TEST_F(GuestValues, MsanAllocRefusesHugeSizes) {
    auto& mem = m_emulator->m_mem;
    mem->initMsan(false);
    EXPECT_EQ(mem->msanAlloc(0xffffffff), 0u);
    EXPECT_EQ(mem->msanAlloc(0xfffffc00), 0u);
    const uint32_t ptr = mem->msanAlloc(16);
    ASSERT_NE(ptr, 0u);
    EXPECT_EQ(mem->msanRealloc(ptr, 0xffffffff), 0u);
    EXPECT_NE(mem->msanAlloc(16), 0u);
}

// Every line of the kernel call log has to format whatever is in the registers.
TEST_F(GuestValues, KernelCallLogFormatsEveryCall) {
    auto& debug = m_emulator->settings.get<Emulator::SettingDebugSettings>();
    debug.get<Emulator::DebugSettings::KernelLog>().value = true;
    auto& cpu = m_emulator->m_cpu;
    for (uint32_t vector : {0xa0, 0xb0, 0xc0}) {
        for (uint32_t call = 0; call < 0x100; call++) {
            cpu->m_regs.GPR.n.t1 = call;
            EXPECT_NO_THROW(cpu->InterceptBIOS<false>(vector)) << std::hex << vector << ":" << call;
        }
    }
}
