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

// The flash chip of a cheat cartridge in the parallel port, an SST29EE020 with pages of 128 bytes.

#include <string.h>

#include <cstdint>
#include <memory>

#include "core/pio-cart.h"
#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "tests/test-system.h"

namespace {

class CartFlash : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldSystem = PCSX::g_system;
        m_oldEmulator = PCSX::g_emulator;
        PCSX::g_system = &m_system;
        m_emulator = std::make_unique<PCSX::Emulator>();
        PCSX::g_emulator = m_emulator.get();
        m_emulator->settings.get<PCSX::Emulator::SettingDynarec>().value = false;
        m_emulator->settings.get<PCSX::Emulator::SettingPIOConnected>().value = true;
        ASSERT_NE(m_emulator->m_mem->init(), -1);
        ASSERT_TRUE(PCSX::R3000Acpu::psxInit());
        memset(&m_emulator->m_cpu->m_regs, 0, sizeof(m_emulator->m_cpu->m_regs));
        m_flash = m_emulator->m_mem->m_exp1;
        memset(m_flash, 0x11, 0x40000);
    }
    void TearDown() override {
        if (m_emulator) {
            if (m_emulator->m_cpu) m_emulator->m_cpu->psxShutdown();
            m_emulator->m_mem->shutdown();
            m_emulator.reset();
        }
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
    }
    void write(uint32_t offset, uint8_t value) {
        m_emulator->m_cpu->m_regs.cycle += 100;
        m_emulator->m_pioCart->write8(0x1f000000 + offset, value);
    }
    void program(uint32_t offset, unsigned count, uint8_t value) {
        write(0x5555, 0xaa);
        write(0x2aaa, 0x55);
        write(0x5555, 0xa0);
        for (unsigned i = 0; i < count; i++) write(offset + i, value);
    }
    // 10ms, the longest the chip takes to program a page.
    void wait() { m_emulator->m_cpu->m_regs.cycle += PCSX::Emulator::m_psxClockSpeed / 100; }
    void expectBytes(uint32_t offset, unsigned count, uint8_t value) {
        for (unsigned i = 0; i < count; i++) ASSERT_EQ(m_flash[offset + i], value) << offset + i;
    }

    uint8_t* m_flash = nullptr;
    std::unique_ptr<PCSX::Emulator> m_emulator;

  private:
    PCSX::Tests::TestSystem m_system;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
};

}  // namespace

TEST_F(CartFlash, WholePages) {
    program(0x1000, 128, 0x22);
    wait();
    program(0x1080, 128, 0x33);
    wait();
    write(0x1000, 0x44);  // protected again
    expectBytes(0x0f80, 128, 0x11);
    expectBytes(0x1000, 128, 0x22);
    expectBytes(0x1080, 128, 0x33);
    expectBytes(0x1100, 128, 0x11);
}

TEST_F(CartFlash, PartOfAPage) {
    program(0x1000, 16, 0x22);
    wait();
    program(0x2000, 128, 0x33);
    expectBytes(0x1000, 16, 0x22);
    expectBytes(0x1010, 112, 0xff);
    expectBytes(0x2000, 128, 0x33);
}

TEST_F(CartFlash, ResetInTheMiddleOfAPage) {
    program(0x1000, 16, 0x22);
    m_emulator->m_pioCart->setLuts();
    program(0x2000, 128, 0x33);
    expectBytes(0x2000, 128, 0x33);
}
