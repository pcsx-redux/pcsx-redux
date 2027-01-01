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

// The patches window and the assembly window find a patch by address, and delete it by the index they found.
// Also the counter mode as the debugger views read it.

#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "core/debug.h"
#include "core/gpu.h"
#include "core/patchmanager.h"
#include "core/psxcounters.h"
#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "spu/interface.h"
#include "tests/test-system.h"

namespace {

using PCSX::Tests::TestSystem;

class DebuggerViews : public ::testing::Test {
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
        memset(&m_emulator->m_cpu->m_regs, 0, sizeof(m_emulator->m_cpu->m_regs));
        m_spu = static_cast<PCSX::SPU::impl*>(m_emulator->m_spu.get());
        m_spu->init();
        ASSERT_TRUE(m_spu->openSynchronous());
        m_emulator->m_gpu = PCSX::GPU::getSoft();
        ASSERT_EQ(m_emulator->m_gpu->init(nullptr), 0);
        m_emulator->m_counters->init();
        write(0xfffe0130, 0x1e988);  // The BIOS value: writes reach RAM
    }
    void TearDown() override {
        if (m_emulator) {
            if (m_emulator->m_gpu) m_emulator->m_gpu->shutdown();
            if (m_spu) m_spu->close();
            if (m_emulator->m_cpu) m_emulator->m_cpu->psxShutdown();
            m_emulator->m_mem->shutdown();
            m_emulator.reset();
        }
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
    }

    uint32_t read(uint32_t address) { return m_emulator->m_mem->read32(address); }
    void write(uint32_t address, uint32_t value) { m_emulator->m_mem->write32(address, value); }

    TestSystem m_system;
    std::unique_ptr<PCSX::Emulator> m_emulator;
    PCSX::SPU::impl* m_spu = nullptr;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
};

using Type = PCSX::PatchManager::Patch::Type;

TEST_F(DebuggerViews, FindsThePatchAtTheAddress) {
    write(0x80010000, 0x11111111);
    write(0x80020000, 0x22222222);
    write(0x80020004, 0x33333333);
    PCSX::PatchManager patches;
    patches.registerPatch(0x80020000, Type::Return);
    patches.registerPatch(0x80010000, Type::NOP);
    EXPECT_EQ(patches.findPatch(0x80030000), -1);
    ASSERT_EQ(patches.findPatch(0x80010000), 0);
    const int index = patches.findPatch(0x80020000);
    ASSERT_EQ(index, 1);
    EXPECT_EQ(patches.getPatch(index).type, Type::Return);
    patches.deletePatch(index);
    EXPECT_EQ(read(0x80020000), 0x22222222);
    EXPECT_EQ(read(0x80020004), 0x33333333);
    EXPECT_EQ(patches.findPatch(0x80020000), -1);
    EXPECT_EQ(patches.findPatch(0x80010000), 0);
    EXPECT_EQ(read(0x80010000), 0);
}

TEST_F(DebuggerViews, DeletingAnInactivePatchLeavesTheMemoryAlone) {
    write(0x80010000, 0x11111111);
    PCSX::PatchManager patches;
    patches.registerPatch(0x80010000, Type::NOP);
    patches.undoPatch(0);
    write(0x80010000, 0x44444444);
    patches.deletePatch(0);
    EXPECT_EQ(patches.getNumPatches(), 0);
    EXPECT_EQ(read(0x80010000), 0x44444444);
}

TEST_F(DebuggerViews, ReactivatingAPatchKeepsTheNewCode) {
    write(0x80010000, 0x11111111);
    PCSX::PatchManager patches;
    patches.registerPatch(0x80010000, Type::NOP);
    patches.undoPatch(0);
    write(0x80010000, 0x44444444);
    patches.doPatch(0);
    EXPECT_EQ(read(0x80010000), 0);
    patches.deletePatch(0);
    EXPECT_EQ(read(0x80010000), 0x44444444);
}

TEST_F(DebuggerViews, OverlappingPatchesPutTheCodeBack) {
    // A Return covers two words. Each of these patches the second or the first of them again.
    for (const uint32_t nop : {0x80010004u, 0x80010000u, 0xa0010004u}) {
        for (const bool nopFirst : {false, true}) {
            for (const bool deleteNopFirst : {false, true}) {
                write(0x80010000, 0x11111111);
                write(0x80010004, 0x22222222);
                const auto expectOriginal = [&]() {
                    EXPECT_EQ(read(0x80010000), 0x11111111) << nop << nopFirst << deleteNopFirst;
                    EXPECT_EQ(read(0x80010004), 0x22222222) << nop << nopFirst << deleteNopFirst;
                };
                PCSX::PatchManager patches;
                if (nopFirst) patches.registerPatch(nop, Type::NOP);
                patches.registerPatch(0x80010000, Type::Return);
                if (!nopFirst) patches.registerPatch(nop, Type::NOP);
                patches.deactivateAll();
                expectOriginal();
                patches.activateAll();
                EXPECT_EQ(read(0x80010004), 0);
                const auto find = [&](Type type) { return patches.getPatch(0).type == type ? 0 : 1; };
                patches.deletePatch(find(deleteNopFirst ? Type::NOP : Type::Return));
                EXPECT_EQ(patches.getNumPatches(), 1);
                EXPECT_EQ(read(nop), deleteNopFirst && nop == 0x80010000 ? 0x03e00008 : 0);
                patches.deletePatch(0);
                expectOriginal();
            }
        }
    }
}

TEST_F(DebuggerViews, OverlappingPatchesShowTheNewest) {
    write(0x80010000, 0x11111111);
    PCSX::PatchManager patches;
    EXPECT_EQ(patches.registerPatch(0x80010000, Type::Return), 0);
    EXPECT_EQ(patches.registerPatch(0x80010000, Type::NOP), 1);
    EXPECT_EQ(patches.registerPatch(0x80000000, Type::NOP), 0);
    EXPECT_EQ(read(0x80010000), 0);
    // The Return goes off and on again, over the NOP.
    patches.undoPatch(1);
    EXPECT_EQ(read(0x80010000), 0);
    patches.doPatch(1);
    EXPECT_EQ(read(0x80010000), 0x03e00008);
    patches.undoPatch(1);
    EXPECT_EQ(read(0x80010000), 0);
    patches.deleteAllPatches();
    EXPECT_EQ(read(0x80010000), 0x11111111);
}

TEST_F(DebuggerViews, FindsThePatchThroughEverySegment) {
    PCSX::PatchManager patches;
    patches.registerPatch(0x80010000, Type::NOP);
    EXPECT_EQ(patches.findPatch(0x00010000), 0);
    EXPECT_EQ(patches.findPatch(0xa0010000), 0);
    EXPECT_EQ(patches.findPatch(0x80010004), -1);
}

TEST(WriteBreakpoint, ComparesTheBytesItWatches) {
    const auto part = PCSX::Debug::watchedPart;
    EXPECT_EQ(part(0x4433aabb, 4, 0x100002, 2), 0x4433);
    EXPECT_EQ(part(0x4433aabb, 4, 0x100000, 2), 0xaabb);
    EXPECT_EQ(part(0x4433aabb, 4, 0x100003, 1), 0x44);
    EXPECT_EQ(part(0xaabb, 2, 0x100001, 1), 0xaa);
    EXPECT_EQ(part(0x4433aabb, 4, 0x100000, 4), 0x4433aabb);
    // A DMA of 16 words.
    EXPECT_EQ(part(0x4433aabb, 64, 0x100004, 1), 0x4433aabb);
    // A byte stored in a word that is watched.
    EXPECT_EQ(part(0xbb, 1, 0x100000, 4), 0xbb);
}

TEST(WriteBreakpoint, SeesNoChangeInAByteThatStaysTheSame) {
    const auto after = PCSX::Debug::afterStore;
    EXPECT_EQ(after(0x12340000, 0, 1, 0x80100000, 0x100000, 4), 0x12340000);
    EXPECT_EQ(after(0x12340000, 0x56, 1, 0x80100003, 0x100000, 4), 0x56340000);
    EXPECT_EQ(after(0x12345678, 0xabcd, 2, 0x80100002, 0x100000, 4), 0xabcd5678);
    EXPECT_EQ(after(0x1234, 0xffffff56, 1, 0x80100001, 0x100000, 2), 0x5634);
    EXPECT_EQ(after(0x12345678, 0xabcd0123, 4, 0x80100000, 0x100000, 4), 0xabcd0123);
    // A range of eight bytes.
    EXPECT_EQ(after(0, 0x12345678, 4, 0x80100000, 0x100000, 8), 0x12345678);
    EXPECT_EQ(after(0, 0x56, 1, 0x80100004, 0x100000, 8), 0x56);
}

TEST_F(DebuggerViews, ABreakpointTellsADMAFromAStore) {
    using Debug = PCSX::Debug;
    auto& debug = m_emulator->m_debug;
    auto& regs = m_emulator->m_cpu->m_regs;
    std::vector<bool> hits;
    debug->addBreakpoint(0x80010000, Debug::BreakpointType::Write, 4, "GUI",
                         [&](const Debug::Breakpoint* self, uint32_t, unsigned, const char* cause) {
                             hits.push_back(self->isDMA(cause));
                             return true;
                         });
    regs.GPR.n.t0 = 0x80010000;
    regs.pc.raw() = 0x80020004;
    debug->process(0x80020000, 0x80020004, 0, 0xad000000, false);  // sw $zero, 0($t0)
    debug->checkDMA(2, 0x00010000, 4, true);
    debug->removeAllBreakpoints();
    EXPECT_EQ(hits, (std::vector<bool>{false, true}));
}

TEST_F(DebuggerViews, PeekingAtACounterModeKeepsItsFlags) {
    constexpr uint32_t c_reachedTarget = 0x800;
    auto& counters = m_emulator->m_counters;
    counters->writeTarget(2, 1000);
    counters->writeMode(2, 0);
    EXPECT_EQ(counters->peekMode(2) & c_reachedTarget, 0);
    m_emulator->m_cpu->m_regs.cycle += 2000;
    counters->update();
    EXPECT_EQ(counters->peekMode(2) & c_reachedTarget, c_reachedTarget);
    EXPECT_EQ(counters->peekMode(2) & c_reachedTarget, c_reachedTarget);
    EXPECT_EQ(counters->readMode(2) & c_reachedTarget, c_reachedTarget);
    EXPECT_EQ(counters->peekMode(2) & c_reachedTarget, 0);
}

}  // namespace
