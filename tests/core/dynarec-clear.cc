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

// A DMA that ends near the top of RAM hands the dynarec a Clear() range running past the end of
// RAM. The invalidation has to wrap around to the bottom of RAM, like the RAM does, and never
// step outside the block table.

#include <cstdint>
#include <memory>
#include <string>

#include "core/arguments.h"
#include "core/commandline.h"
#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/system.h"
#include "gtest/gtest.h"

#if defined(DYNAREC_X86_64)
#include "core/DynaRec_x64/recompiler.h"

namespace {

// Reach the block table without widening the class: naming a private member in an explicit
// instantiation is allowed, and the friend function hands the pointer-to-member out.
template <typename Tag, typename Tag::type Member>
struct Expose {
    friend typename Tag::type get(Tag) { return Member; }
};
struct RamBlocks {
    using type = DynarecCallback* DynaRecCPU::*;
    friend type get(RamBlocks);
};
struct UncompiledBlock {
    using type = DynarecCallback DynaRecCPU::*;
    friend type get(UncompiledBlock);
};
template struct Expose<RamBlocks, &DynaRecCPU::m_ramBlocks>;
template struct Expose<UncompiledBlock, &DynaRecCPU::m_uncompiledBlock>;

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

class DynarecClear : public ::testing::Test {
  protected:
    void start(bool eightMegabytes) {
        m_oldSystem = PCSX::g_system;
        m_oldEmulator = PCSX::g_emulator;
        PCSX::g_system = &m_system;
        m_emulator = std::make_unique<PCSX::Emulator>();
        PCSX::g_emulator = m_emulator.get();
        m_emulator->settings.get<PCSX::Emulator::SettingDynarec>().value = false;
        m_emulator->settings.get<PCSX::Emulator::Setting8MB>().value = eightMegabytes;
        ASSERT_NE(m_emulator->m_mem->init(), -1);
        // The retail RAM_SIZE value: an 8MB window.
        m_emulator->m_mem->writeHardwareRegister<0x1060>(uint32_t(0xb88));
        m_dynarec = std::make_unique<DynaRecCPU>();
        ASSERT_TRUE(m_dynarec->Init());
        m_ramSize = eightMegabytes ? 0x800000 : 0x200000;
        m_blocks = m_dynarec.get()->*get(RamBlocks{});
        m_uncompiled = m_dynarec.get()->*get(UncompiledBlock{});
        // Pretend every block is compiled, so the cleared ones stand out.
        for (uint32_t i = 0; i < m_ramSize / 4; i++) m_blocks[i] = compiled();
    }
    void TearDown() override {
        if (m_dynarec) m_dynarec->Shutdown();
        m_dynarec.reset();
        if (m_emulator) {
            m_emulator->m_mem->shutdown();
            m_emulator.reset();
        }
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
    }
    static DynarecCallback compiled() { return reinterpret_cast<DynarecCallback>(uintptr_t(0x1234)); }
    bool cleared(uint32_t block) { return m_blocks[block] == m_uncompiled; }
    uint32_t countCleared() {
        uint32_t count = 0;
        for (uint32_t i = 0; i < m_ramSize / 4; i++) count += cleared(i) ? 1 : 0;
        return count;
    }
    // Clear 16 words from 4 words below the top of RAM: the last 4 blocks and the first 12.
    void expectWrapped(uint32_t address) {
        for (uint32_t i = 0; i < m_ramSize / 4; i++) m_blocks[i] = compiled();
        m_dynarec->Clear(address, 16);
        const uint32_t last = m_ramSize / 4 - 1;
        EXPECT_FALSE(cleared(last - 4)) << std::hex << address;
        for (uint32_t i = 0; i < 4; i++) EXPECT_TRUE(cleared(last - i)) << std::hex << address;
        for (uint32_t i = 0; i < 12; i++) EXPECT_TRUE(cleared(i)) << std::hex << address;
        EXPECT_FALSE(cleared(12)) << std::hex << address;
        EXPECT_EQ(countCleared(), 16u) << std::hex << address;
    }

    TestSystem m_system;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
    std::unique_ptr<PCSX::Emulator> m_emulator;
    std::unique_ptr<DynaRecCPU> m_dynarec;
    uint32_t m_ramSize = 0;
    DynarecCallback* m_blocks = nullptr;
    DynarecCallback m_uncompiled = nullptr;
};

TEST_F(DynarecClear, TwoMegabytesWrapsAtTheTopOfRam) {
    start(false);
    for (uint32_t segment : {0x00000000u, 0x80000000u, 0xa0000000u}) expectWrapped(segment + 0x1ffff0);
}

TEST_F(DynarecClear, TwoMegabytesMirrorsLandOnTheirRam) {
    start(false);
    // A 24-bit MADR reaches the mirrors past 2MB; the last mirror ends at the top of the window.
    expectWrapped(0x7ffff0);
    for (uint32_t i = 0; i < m_ramSize / 4; i++) m_blocks[i] = compiled();
    m_dynarec->Clear(0x00200000, 1);
    EXPECT_TRUE(cleared(0));
    EXPECT_EQ(countCleared(), 1u);
}

TEST_F(DynarecClear, EightMegabytesWrapsAtTheTopOfRam) {
    start(true);
    for (uint32_t segment : {0x00000000u, 0x80000000u, 0xa0000000u}) expectWrapped(segment + 0x7ffff0);
}

// Until the BIOS sets RAM_SIZE, an 8MB machine has its first 2MB mapped four times.
TEST_F(DynarecClear, EightMegabytesBeforeRamSizeClearsEveryCopy) {
    start(true);
    m_emulator->m_mem->writeHardwareRegister<0x1060>(uint32_t(0x888));
    m_dynarec->Clear(0x1ffffc, 2);
    for (uint32_t copy = 0; copy < 4; copy++) {
        EXPECT_TRUE(cleared(copy * 0x80000)) << copy;
        EXPECT_TRUE(cleared(copy * 0x80000 + 0x7ffff)) << copy;
    }
    EXPECT_EQ(countCleared(), 8u);
}

TEST_F(DynarecClear, UnalignedAddressEnds) {
    start(false);
    m_dynarec->Clear(0xbe00ffff, 1);
    m_dynarec->Clear(0x1fffff, 1);
    EXPECT_TRUE(cleared(0x7ffff));
    EXPECT_EQ(countCleared(), 1u);
}

TEST_F(DynarecClear, LongerThanRamClearsEachBlockOnce) {
    start(false);
    m_dynarec->Clear(0x1ffff0, 0x1000000);
    EXPECT_EQ(countCleared(), m_ramSize / 4);
}

TEST_F(DynarecClear, OutsideRamLeavesRamBlocksAlone) {
    start(false);
    // KSEG2 and the KUSEG space past the RAM window share no bits that make them RAM.
    m_dynarec->Clear(0xc0000000, 1);
    m_dynarec->Clear(0x20000000, 1);
    m_dynarec->Clear(0x1f800000, 1);
    EXPECT_EQ(countCleared(), 0u);
}

}  // namespace

#endif
