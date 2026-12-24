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

// The read LUT maps the RAM window the guest's RAM_SIZE register asks the DRAM controller
// for, with the RAM behind it mirrored, and leaves the pages past it unmapped. The loader
// bound asks those same LUTs where a binary may go.

#include <string.h>

#include <cstdint>
#include <memory>
#include <string>

#include "core/arguments.h"
#include "core/commandline.h"
#include "core/pio-cart.h"
#include "core/psxemulator.h"
#include "core/psxhw.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/system.h"
#include "gtest/gtest.h"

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
    void log(PCSX::LogClass, std::string&&) override { m_logs++; }
    unsigned m_logs = 0;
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

constexpr uint32_t c_1MB = 0x100000;

class MemoryRamSize : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldSystem = PCSX::g_system;
        m_oldEmulator = PCSX::g_emulator;
        PCSX::g_system = &m_system;
        m_emulator = std::make_unique<PCSX::Emulator>();
        PCSX::g_emulator = m_emulator.get();
        m_emulator->settings.get<PCSX::Emulator::SettingDynarec>().value = false;
        ASSERT_NE(m_emulator->m_mem->init(), -1);
        // HW::reset reaches into the counters, which need the CPU.
        ASSERT_TRUE(PCSX::R3000Acpu::psxInit());
        // psxInit leaves the registers as the allocator found them; psxReset is what zeroes them.
        memset(&m_emulator->m_cpu->m_regs, 0, sizeof(m_emulator->m_cpu->m_regs));
        m_emulator->m_cpu->m_regs.cycle = 0;
        m_mem = m_emulator->m_mem.get();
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
    void setRamSize(uint32_t value) { m_emulator->m_hw->write32(0x1f801060, value); }
    void* page(uint32_t p) { return m_mem->m_readLUT[p]; }
    // The last page of the window is mapped and the next one isn't, in all three segments.
    void expectWindow(uint32_t window) {
        const uint32_t last = (window >> 16) - 1;
        for (uint32_t segment : {0x0000u, 0x8000u, 0xa000u}) {
            EXPECT_NE(page(segment + last), nullptr) << std::hex << segment + last;
            if (window < 0x800000) EXPECT_EQ(page(segment + last + 1), nullptr) << std::hex << segment + last + 1;
        }
        EXPECT_EQ(page(0x0080), nullptr);
        EXPECT_EQ(page(0x8080), nullptr);
        EXPECT_EQ(page(0xa080), nullptr);
    }

    TestSystem m_system;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
    std::unique_ptr<PCSX::Emulator> m_emulator;
    PCSX::Memory* m_mem = nullptr;
};

}  // namespace

TEST(MemoryRamWindow, DocumentedBankSizes) {
    // Bits 11-8 of RAM_SIZE, two banks of the same size.
    EXPECT_EQ(PCSX::Memory::ramWindow(0x0000), 1 * c_1MB);
    EXPECT_EQ(PCSX::Memory::ramWindow(0x0300), 4 * c_1MB);
    EXPECT_EQ(PCSX::Memory::ramWindow(0x0400), 2 * c_1MB);
    EXPECT_EQ(PCSX::Memory::ramWindow(0x0700), 8 * c_1MB);
    EXPECT_EQ(PCSX::Memory::ramWindow(0x0800), 2 * c_1MB);
    EXPECT_EQ(PCSX::Memory::ramWindow(0x0b00), 8 * c_1MB);
    EXPECT_EQ(PCSX::Memory::ramWindow(0x0c00), 4 * c_1MB);
    EXPECT_EQ(PCSX::Memory::ramWindow(0x0f00), 16 * c_1MB);
    // Only bits 8-11 count.
    EXPECT_EQ(PCSX::Memory::ramWindow(0x0b88), 8 * c_1MB);
    EXPECT_EQ(PCSX::Memory::ramWindow(0x0888), 2 * c_1MB);
    EXPECT_EQ(PCSX::Memory::ramWindow(0xfffff0ff), 1 * c_1MB);
}

TEST_F(MemoryRamSize, ResetValueKeepsTheWholeWindow) { expectWindow(8 * c_1MB); }

TEST_F(MemoryRamSize, Retail0B88MapsEightMegabytesOfMirrors) {
    setRamSize(0xb88);
    expectWindow(8 * c_1MB);
    // 2MB of RAM behind the window, so every 2MB repeats.
    EXPECT_EQ(page(0x0020), page(0x0000));
    EXPECT_EQ(page(0x0060), page(0x0000));
    EXPECT_EQ(page(0x807f), page(0x001f));
    EXPECT_NE(page(0x0001), page(0x0000));
}

TEST_F(MemoryRamSize, Value0888MapsTwoMegabytes) {
    setRamSize(0x888);
    expectWindow(2 * c_1MB);
}

TEST_F(MemoryRamSize, OtherDocumentedWindows) {
    setRamSize(0x088);
    expectWindow(1 * c_1MB);
    setRamSize(0x388);
    expectWindow(4 * c_1MB);
    EXPECT_EQ(page(0x0020), page(0x0000));
    // An enabled /RAS1 holds no chips on a 2MB console: only /RAS0 maps RAM.
    setRamSize(0x488);
    expectWindow(1 * c_1MB);
    setRamSize(0xc88);
    expectWindow(2 * c_1MB);
    setRamSize(0x788);
    expectWindow(4 * c_1MB);
    // 16MB is past what the LUTs cover; the first 8MB stay mapped.
    setRamSize(0xf88);
    expectWindow(8 * c_1MB);
}

TEST_F(MemoryRamSize, EightMegabytesBehindTheWindow) {
    m_emulator->settings.get<PCSX::Emulator::Setting8MB>().value = true;
    setRamSize(0xb88);
    expectWindow(8 * c_1MB);
    EXPECT_NE(page(0x0020), page(0x0000));
    EXPECT_EQ(m_mem->ramSize(), 8 * c_1MB);
    // Bit 8 clear asks for 2MB, whatever the setting says.
    setRamSize(0xa88);
    EXPECT_EQ(m_mem->ramSize(), 2 * c_1MB);
}

TEST_F(MemoryRamSize, HardwareResetRestoresTheWholeWindow) {
    setRamSize(0x888);
    expectWindow(2 * c_1MB);
    m_emulator->m_hw->reset();
    expectWindow(8 * c_1MB);
}

TEST_F(MemoryRamSize, WriteLUTFollowsTheReadLUT) {
    m_mem->setBIU(0x1e988);
    setRamSize(0x888);
    EXPECT_NE(m_mem->m_writeLUT[0x801f], nullptr);
    EXPECT_EQ(m_mem->m_writeLUT[0x8020], nullptr);
}

TEST_F(MemoryRamSize, LoadSpansInTheRetailWindow) {
    setRamSize(0xb88);
    EXPECT_FALSE(m_mem->checkLoadSpan(0x80010000, 0x800).has_value());
    EXPECT_FALSE(m_mem->checkLoadSpan(0x80600000, 0x800).has_value());
    EXPECT_FALSE(m_mem->checkLoadSpan(0x807ff800, 0x800).has_value());
    EXPECT_TRUE(m_mem->checkLoadSpan(0x807ff800, 0x804).has_value());
    EXPECT_FALSE(m_mem->checkLoadSpan(0x80000000, 2 * c_1MB).has_value());
    EXPECT_TRUE(m_mem->checkLoadSpan(0x80000000, 2 * c_1MB + 1).has_value());
    EXPECT_TRUE(m_mem->checkLoadSpan(0x80010000, 0x40000000).has_value());
    EXPECT_FALSE(m_mem->checkLoadSpan(0xbfc00000, 0x80000).has_value());
    EXPECT_TRUE(m_mem->checkLoadSpan(0xbfc7f800, 0x804).has_value());
    EXPECT_TRUE(m_mem->checkLoadSpan(0x1f800000, 0x100).has_value());
    EXPECT_TRUE(m_mem->checkLoadSpan(0xc0000000, 0x800).has_value());
    EXPECT_TRUE(m_mem->checkLoadSpan(0xfffff000, 0x2000).has_value());
}

TEST_F(MemoryRamSize, LoadSpansFollowTheWindow) {
    setRamSize(0x888);
    EXPECT_FALSE(m_mem->checkLoadSpan(0x801ff800, 0x800).has_value());
    EXPECT_TRUE(m_mem->checkLoadSpan(0x801ff800, 0x804).has_value());
    EXPECT_TRUE(m_mem->checkLoadSpan(0x80600000, 0x800).has_value());
}

TEST_F(MemoryRamSize, EightMegabytesFillTheSecondBank) {
    m_emulator->settings.get<PCSX::Emulator::Setting8MB>().value = true;
    setRamSize(0x788);
    expectWindow(8 * c_1MB);
}

namespace {

// Memory control as the BIOS and the nugget runtime leave it (EXP1 and BIOS ROM 512KB, EXP2 256 bytes).
class MemoryBusError : public MemoryRamSize {
  protected:
    void SetUp() override {
        MemoryRamSize::SetUp();
        auto& hw = *m_emulator->m_hw;
        hw.write32(0x1f801000, 0x1f000000);
        hw.write32(0x1f801004, 0x1f802000);
        hw.write32(0x1f801008, 0x0013243f);
        hw.write32(0x1f80100c, 0x00003022);
        hw.write32(0x1f801010, 0x0013243f);
        hw.write32(0x1f80101c, 0x00080777);
        setRamSize(0xb88);
    }
    void lua(const char* code) { (*m_emulator->m_lua).load(code, "test"); }
    double luaNumber(const char* name) {
        auto L = *m_emulator->m_lua;
        L.getfield(name, LUA_GLOBALSINDEX);
        const double value = L.isnil() ? -1 : L.tonumber();
        L.pop();
        return value;
    }
    // Runs one store, t1 to t0 + offset, through the interpreter, and says whether it took DBE.
    bool storeTakesBusError(uint32_t opcode, uint32_t base, int16_t offset, uint32_t value) {
        auto& regs = m_emulator->m_cpu->m_regs;
        // The interpreter's dispatch tables are picked here, which psxInit leaves to the reset path.
        m_emulator->m_cpu->SetPGXPMode(0);
        const uint32_t instructions[2] = {(opcode << 26) | (8 << 21) | (9 << 16) | uint16_t(offset), 0};
        memcpy(&m_mem->m_wram[0x10000], instructions, sizeof(instructions));
        regs.GPR.r[8] = base;
        regs.GPR.r[9] = value;
        regs.pc.raw() = 0x80010000;
        const auto result = m_emulator->m_cpu->RunUntil(0x80010004, 100);
        return (result == PCSX::R3000Acpu::RunUntilResult::Exception) && (((regs.CP0.n.Cause >> 2) & 0x1f) == 7);
    }
};

constexpr uint32_t c_opSW = 0x2b;
constexpr uint32_t c_opSWL = 0x2a;
constexpr uint32_t c_opSWR = 0x2e;

}  // namespace

TEST_F(MemoryBusError, MeasuredFaults) {
    for (uint32_t address :
         {0x1f800400u, 0x9f800400u, 0x1f800800u, 0x1f800ffcu, 0xbf800000u, 0xbf800400u, 0x1f801024u, 0x1f801064u,
          0x1f801200u, 0x1f801830u, 0x1f801a00u, 0x1f802100u, 0x1f802ffcu, 0x1f803000u, 0x1f803ffcu, 0x1f080000u,
          0x1f7ffffcu, 0x1fc80000u, 0x1fd00000u, 0x00800000u, 0x80800000u, 0xa0800000u, 0x00c00000u}) {
        EXPECT_TRUE(m_mem->decodesBusError(address)) << std::hex << address;
    }
}

TEST_F(MemoryBusError, MeasuredNonFaults) {
    for (uint32_t address :
         {0x1f8003fcu, 0x1f801130u, 0x1f801c00u, 0x1f801e80u, 0x1f801ffcu, 0x1f802000u, 0x1f802080u, 0x1f000000u,
          0x1f07fffcu, 0x1fa00000u, 0x1fc7fffcu, 0x007ffffcu, 0x807ffffcu, 0xbfc00000u, 0xbf801000u}) {
        EXPECT_FALSE(m_mem->decodesBusError(address)) << std::hex << address;
    }
}

TEST_F(MemoryBusError, FollowsRamSize) {
    setRamSize(0x888);
    EXPECT_FALSE(m_mem->decodesBusError(0x801ffffc));
    EXPECT_TRUE(m_mem->decodesBusError(0x80200000));
    setRamSize(0x088);
    EXPECT_TRUE(m_mem->decodesBusError(0x80100000));
    // An empty /RAS1 answers without a bus error, and is left unmapped: it reads all ones.
    setRamSize(0x488);
    EXPECT_FALSE(m_mem->decodesBusError(0x80100000));
    EXPECT_TRUE(m_mem->decodesBusError(0x80200000));
    EXPECT_EQ(page(0x8010), nullptr);
    setRamSize(0xf88);
    EXPECT_FALSE(m_mem->decodesBusError(0x80800000));
    EXPECT_FALSE(m_mem->decodesBusError(0x80fffffc));
    // RAM_SIZE reads 0 until the BIOS writes it, and nothing faults then.
    setRamSize(0);
    EXPECT_FALSE(m_mem->decodesBusError(0x80800000));
}

TEST_F(MemoryBusError, IsolatedAccessesNeverFault) {
    m_emulator->m_cpu->m_regs.CP0.n.Status |= 0x10000;
    EXPECT_FALSE(m_mem->decodesBusError(0x1f800400));
    EXPECT_FALSE(m_mem->decodesBusError(0x80800000));
}

TEST_F(MemoryBusError, OnlyArmedAccessesFault) {
    m_mem->m_hard[0x400] = 0x5a;
    // Unarmed, as from a debugger or DMA: no fault, the store lands as it always did.
    m_mem->write32(0x1f800400, 0x12345678);
    EXPECT_FALSE(m_mem->m_busErrorTaken);
    EXPECT_EQ(m_mem->m_hard[0x400], 0x78);
    // Armed, as from a guest store: the fault is taken and nothing is stored.
    m_mem->m_hard[0x400] = 0x5a;
    m_mem->m_busErrorArmed = true;
    m_mem->write32(0x1f800400, 0x12345678);
    EXPECT_TRUE(m_mem->m_busErrorTaken);
    EXPECT_FALSE(m_mem->m_busErrorArmed);
    EXPECT_EQ(m_mem->m_hard[0x400], 0x5a);
    m_mem->m_busErrorTaken = false;
    // An armed access that doesn't fault disarms without a fault.
    m_mem->m_busErrorArmed = true;
    m_mem->read32(0x1f801130);
    EXPECT_FALSE(m_mem->m_busErrorTaken);
    EXPECT_FALSE(m_mem->m_busErrorArmed);
}

// SWL and SWR read the word they merge into, but that read is the emulator's: whether they fault,
// and which Lua handler answers, is decided by the store, as for SW.
TEST_F(MemoryBusError, PartialStoresFaultLikeSW) {
    for (uint32_t opcode : {c_opSW, c_opSWL, c_opSWR}) {
        EXPECT_TRUE(storeTakesBusError(opcode, 0x80800000, opcode == c_opSW ? 0 : 1, 0x12345678)) << opcode;
    }
}

TEST_F(MemoryBusError, PartialStoresIgnoreAReadHandler) {
    lua("function UnknownMemoryRead(address, size) return 0 end");
    for (uint32_t opcode : {c_opSW, c_opSWL, c_opSWR}) {
        EXPECT_TRUE(storeTakesBusError(opcode, 0x80800000, opcode == c_opSW ? 0 : 1, 0x12345678)) << opcode;
    }
}

// A Lua device in the gap keeps the bytes a partial store leaves alone: the merge read asks its read
// handler for them, and its write handler gets the merged word.
TEST_F(MemoryBusError, PartialStoresMergeWithALuaDevice) {
    lua("function UnknownMemoryRead(address, size) return 0x11223344 end");
    lua("function UnknownMemoryWrite(address, size, value) stored = value return true end");
    EXPECT_FALSE(storeTakesBusError(c_opSWL, 0x80800000, 1, 0xaabbccdd));
    EXPECT_EQ(luaNumber("stored"), double(0x1122aabb));
    EXPECT_FALSE(storeTakesBusError(c_opSWR, 0x80800000, 1, 0xaabbccdd));
    EXPECT_EQ(luaNumber("stored"), double(0xbbccdd44));
    // In the scratchpad page the merge read must not fall through to the scratchpad behind the gap.
    m_mem->m_hard[0x400] = 0xef;
    m_mem->m_hard[0x401] = 0xbe;
    m_mem->m_hard[0x402] = 0xad;
    m_mem->m_hard[0x403] = 0xde;
    EXPECT_FALSE(storeTakesBusError(c_opSWL, 0xbf800400, 1, 0xaabbccdd));
    EXPECT_EQ(luaNumber("stored"), double(0x1122aabb));
}

// In data cache mode a cached load from RAM fills a scratchpad word, and a store doesn't. The word SWL
// and SWR merge into isn't loaded by the guest, so it fills nothing. The dynarecs read it with read32Masked.
TEST_F(MemoryBusError, PartialStoresLeaveTheScratchpadAlone) {
    m_mem->write32(0xfffe0130, 0x1e980);
    auto scratchpad = [this]() { return m_mem->read32(0x9f800010); };
    m_mem->write32(0xa0020010, 0x11223344);
    m_mem->write32(0x9f800010, 0xdeadbeef);
    EXPECT_FALSE(storeTakesBusError(c_opSWL, 0x80020010, 1, 0xaabbccdd));
    EXPECT_EQ(m_mem->read32(0xa0020010), 0x1122aabbu);
    EXPECT_EQ(scratchpad(), 0xdeadbeefu);
    EXPECT_FALSE(storeTakesBusError(c_opSWR, 0x80020010, 1, 0xaabbccdd));
    EXPECT_EQ(m_mem->read32(0xa0020010), 0xbbccddbbu);
    EXPECT_EQ(scratchpad(), 0xdeadbeefu);
    EXPECT_EQ(m_mem->read32Masked(0x80020010, 0), 0xbbccddbbu);
    EXPECT_EQ(scratchpad(), 0xdeadbeefu);
    // LWL and LWR are loads.
    EXPECT_EQ(m_mem->read32Masked(0x80020010, PCSX::Memory::leftByteMask(1)), 0xbbccddbbu);
    EXPECT_EQ(scratchpad(), 0xbbccddbbu);
}

// The bytes SWL and SWR keep read as 0 from a FIFO, but the same low address bits are the i-cache when it is isolated,
// and RAM in the msan range.
TEST_F(MemoryBusError, PartialStoresOnlySkipRealFIFOs) {
    m_mem->write32(0xfffe0130, 0x1e988);
    auto& status = m_emulator->m_cpu->m_regs.CP0.n.Status;
    status |= 0x10000;
    m_mem->write32(0x9f801810, 0x11223344);
    EXPECT_EQ(m_mem->read32Masked(0x9f801810, 0), 0x11223344u);
    status &= ~0x10000;
    m_mem->initMsan(true);
    const uint32_t start = m_mem->msanAlloc(0x20000000);
    ASSERT_EQ(start & 0xf0000000, 0x20000000u);
    m_mem->write32(0x3f801810, 0x55667788);
    EXPECT_EQ(m_mem->read32Masked(0x3f801810, 0), 0x55667788u);
}

TEST_F(MemoryBusError, PartialStoresReachAWriteHandler) {
    lua("function UnknownMemoryWrite(address, size, value) stores = (stores or 0) + 1 return true end");
    int stores = 0;
    for (uint32_t opcode : {c_opSW, c_opSWL, c_opSWR}) {
        EXPECT_FALSE(storeTakesBusError(opcode, 0x80800000, opcode == c_opSW ? 0 : 1, 0x12345678)) << opcode;
        EXPECT_EQ(luaNumber("stores"), ++stores) << opcode;
    }
}

// A Lua handler stands in for a device in the gap: an armed access there reaches the handler and
// nothing else, even where the address falls in the scratchpad or I/O page.
TEST_F(MemoryBusError, LuaHandlersAnswerInTheGap) {
    lua("function UnknownMemoryRead(address, size) reads = address return 0x1234 end");
    lua("function UnknownMemoryWrite(address, size, value) writes = value return true end");
    m_mem->m_hard[0x400] = 0x5a;
    for (uint32_t address : {0x1f800400u, 0x1f801200u, 0x80800000u}) {
        m_mem->m_busErrorArmed = true;
        EXPECT_EQ(m_mem->read32(address), 0x1234u) << std::hex << address;
        EXPECT_FALSE(m_mem->m_busErrorTaken) << std::hex << address;
        EXPECT_EQ(luaNumber("reads"), address) << std::hex << address;
        m_mem->m_busErrorArmed = true;
        m_mem->write32(address, address ^ 0xff);
        EXPECT_FALSE(m_mem->m_busErrorTaken) << std::hex << address;
        EXPECT_EQ(luaNumber("writes"), address ^ 0xff) << std::hex << address;
    }
    m_mem->m_busErrorArmed = true;
    EXPECT_EQ(m_mem->read8(0x1f800400), 0x34u);
    m_mem->m_busErrorArmed = true;
    EXPECT_EQ(m_mem->read16(0x1f800400), 0x1234u);
    m_mem->m_busErrorArmed = true;
    m_mem->write8(0x1f800400, 0x77);
    EXPECT_EQ(luaNumber("writes"), 0x77);
    m_mem->m_busErrorArmed = true;
    m_mem->write16(0x1f800400, 0x7788);
    EXPECT_EQ(luaNumber("writes"), 0x7788);
    // The scratchpad page's backing memory was neither read nor written.
    EXPECT_EQ(m_mem->m_hard[0x400], 0x5a);
}

// The BIOS pages stay mapped in the read LUT whatever the BIOS delay/size register says, so the
// mapped path checks an armed load against that window too.
TEST_F(MemoryBusError, BiosWindowBoundsMappedLoads) {
    m_emulator->m_hw->write32(0x1f801010, 0x0010243f);  // 64KB
    const uint32_t word = 0x423e0404;
    memcpy(&m_mem->m_bios[0xfffc], &word, sizeof(word));
    memcpy(&m_mem->m_bios[0x10000], &word, sizeof(word));
    ASSERT_NE(page(0xbfc1), nullptr);
    for (uint32_t base : {0x1fc00000u, 0x9fc00000u, 0xbfc00000u}) {
        EXPECT_FALSE(m_mem->decodesBusError(base + 0xfffc)) << std::hex << base;
        EXPECT_TRUE(m_mem->decodesBusError(base + 0x10000)) << std::hex << base;
        m_mem->m_busErrorArmed = true;
        EXPECT_EQ(m_mem->read32(base + 0xfffc), word) << std::hex << base;
        EXPECT_FALSE(m_mem->m_busErrorTaken) << std::hex << base;
        m_mem->m_busErrorArmed = true;
        m_mem->read32(base + 0x10000);
        EXPECT_TRUE(m_mem->m_busErrorTaken) << std::hex << base;
        m_mem->m_busErrorTaken = false;
        m_mem->m_busErrorArmed = true;
        m_mem->read16(base + 0x10000);
        EXPECT_TRUE(m_mem->m_busErrorTaken) << std::hex << base;
        m_mem->m_busErrorTaken = false;
        m_mem->m_busErrorArmed = true;
        m_mem->read8(base + 0x10000);
        EXPECT_TRUE(m_mem->m_busErrorTaken) << std::hex << base;
        m_mem->m_busErrorTaken = false;
        // Unarmed, as from the debugger or an instruction fetch, the ROM still reads.
        EXPECT_EQ(m_mem->read32(base + 0x10000), word) << std::hex << base;
        EXPECT_FALSE(m_mem->m_busErrorTaken) << std::hex << base;
    }
    // A Lua handler answers there as it does in the other gaps.
    lua("function UnknownMemoryRead(address, size) return 0x1234 end");
    m_mem->m_busErrorArmed = true;
    EXPECT_EQ(m_mem->read32(0xbfc10000), 0x1234u);
    EXPECT_FALSE(m_mem->m_busErrorTaken);
}

namespace {

// The debugger is on and the i-cache enabled, as while a game runs: an unknown address logs and pauses.
class MemoryExpansion : public MemoryBusError {
  protected:
    using DebugSettings = PCSX::Emulator::DebugSettings;
    void SetUp() override {
        MemoryBusError::SetUp();
        m_mem->write32(0xfffe0130, 0x1e988);
        debugSettings().get<DebugSettings::Debug>().value = true;
        m_system.resume();
    }
    DebugSettings::type& debugSettings() { return m_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>(); }
    void readAll(uint32_t address) {
        EXPECT_EQ(m_mem->read8(address), 0xff) << std::hex << address;
        EXPECT_EQ(m_mem->read16(address), 0xffff) << std::hex << address;
        EXPECT_EQ(m_mem->read32(address), 0xffffffff) << std::hex << address;
    }
    void writeAll(uint32_t address) {
        m_mem->write8(address, 0);
        m_mem->write16(address, 0);
        m_mem->write32(address, 0);
    }
    // Whether the accesses since the last call logged and paused. They do both or neither.
    bool caught(unsigned accesses) {
        const bool paused = !m_system.running();
        EXPECT_EQ(m_system.m_logs, paused ? accesses : 0);
        m_system.m_logs = 0;
        m_system.resume();
        return paused;
    }
};

}  // namespace

TEST_F(MemoryExpansion, EmptyWindowIsQuiet) {
    for (uint32_t address : {0x1f000000u, 0x1f000004u, 0x1f000080u, 0x9f000080u, 0xbf000084u, 0x1f07fffcu}) {
        readAll(address);
        EXPECT_FALSE(caught(3)) << std::hex << address;
        writeAll(address);
        EXPECT_FALSE(caught(3)) << std::hex << address;
        readAll(address);
        EXPECT_FALSE(caught(3)) << std::hex << address;
    }
}

// Running code from the empty port is a lost program, not a probe.
TEST_F(MemoryExpansion, FetchesAreCaught) {
    EXPECT_EQ(m_mem->read32(0x1f000080, PCSX::Memory::ReadType::Instr), 0xffffffff);
    EXPECT_TRUE(caught(1));
}

TEST_F(MemoryExpansion, FollowsTheWindow) {
    readAll(0x1f080000);
    EXPECT_TRUE(caught(3));
    writeAll(0x1f080000);
    EXPECT_TRUE(caught(3));
    auto& hw = *m_emulator->m_hw;
    hw.write32(0x1f801008, 0x0014243f);
    readAll(0x1f080000);
    EXPECT_FALSE(caught(3));
    hw.write32(0x1f801000, 0x1f400000);
    readAll(0x1f000000);
    EXPECT_TRUE(caught(3));
    readAll(0x1f400000);
    EXPECT_FALSE(caught(3));
    // Before the BIOS sets the registers, the whole region.
    hw.write32(0x1f801000, 0);
    hw.write32(0x1f801008, 0);
    readAll(0x1f7ffffc);
    EXPECT_FALSE(caught(3));
}

TEST_F(MemoryExpansion, SettingCatchesAccesses) {
    debugSettings().get<DebugSettings::EmptyExpansion>().value = true;
    readAll(0x1f000080);
    EXPECT_TRUE(caught(3));
    writeAll(0x1f000080);
    EXPECT_TRUE(caught(3));
    // Without the debugger, it only logs.
    debugSettings().get<DebugSettings::Debug>().value = false;
    readAll(0x1f000080);
    EXPECT_TRUE(m_system.running());
    EXPECT_EQ(m_system.m_logs, 3);
}

// A cartridge register is 8 bits wide: wider reads put the byte at the lowest address first.
TEST_F(MemoryExpansion, CartridgeRegisterWidths) {
    m_emulator->settings.get<PCSX::Emulator::SettingPIOConnected>().value = true;
    m_emulator->m_pioCart->setSwitch(true);
    EXPECT_EQ(m_mem->read8(0x1f060000), 0xff);
    EXPECT_EQ(m_mem->read8(0x1f060001), 0x00);
    EXPECT_EQ(m_mem->read8(0x1f060002), 0xfe);
    EXPECT_EQ(m_mem->read16(0x1f060000), 0x00ff);
    EXPECT_EQ(m_mem->read16(0x1f060002), 0xfffe);
    EXPECT_EQ(m_mem->read32(0x1f060000), 0xfffe00ff);
}
