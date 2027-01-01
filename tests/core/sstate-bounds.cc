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

// Save states carry indices into fixed buffers. A damaged state must not be able to push them out of
// those buffers: the first controller, memory card, CD-ROM or sound access after the load uses them.

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>

#include "core/callstacks.h"
#include "core/cdrom.h"
#include "core/gpu.h"
#include "core/pad.h"
#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/sio.h"
#include "core/sstate.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "spu/interface.h"
#include "support/protobuf.h"
#include "tests/test-system.h"

namespace {

using namespace PCSX;

// Only the fields these tests damage or read back, by the names and numbers they have in sstate.h.
typedef Protobuf::Field<Protobuf::UInt32, TYPESTRING("dataFIFOIndex"), 2> FIFOIndex;
typedef Protobuf::Field<Protobuf::UInt32, TYPESTRING("dataFIFOSize"), 3> FIFOSize;
typedef Protobuf::Field<Protobuf::UInt32, TYPESTRING("dataFIFOPending"), 4> FIFOPending;
typedef Protobuf::Message<TYPESTRING("CDRom"), FIFOIndex, FIFOSize, FIFOPending> CD;
typedef Protobuf::MessageField<CD, TYPESTRING("cdrom"), 15> CDField;
typedef Protobuf::Field<Protobuf::UInt32, TYPESTRING("buffer_max_index"), 6> BufferMaxIndex;
typedef Protobuf::Field<Protobuf::UInt32, TYPESTRING("buffer_index"), 7> BufferIndex;
typedef Protobuf::Field<Protobuf::UInt32, TYPESTRING("pad_state"), 12> PadState;
typedef Protobuf::Field<Protobuf::UInt8, TYPESTRING("currentdevice"), 15> CurrentDevice;
typedef Protobuf::Field<Protobuf::UInt16, TYPESTRING("mcd1_commandticks"), 20> CommandTicks;
typedef Protobuf::Field<Protobuf::UInt8, TYPESTRING("mcd1_currentcommand"), 21> CurrentCommand;
typedef Protobuf::Field<Protobuf::UInt16, TYPESTRING("mcd1_sector"), 22> Sector;
typedef Protobuf::Field<Protobuf::UInt32, TYPESTRING("mcd1_dataoffset"), 23> DataOffset;
typedef Protobuf::Message<TYPESTRING("SIO"), BufferMaxIndex, BufferIndex, PadState, CurrentDevice, CommandTicks,
                          CurrentCommand, Sector, DataOffset>
    Serial;
typedef Protobuf::MessageField<Serial, TYPESTRING("sio"), 7> SerialField;
typedef Protobuf::Field<Protobuf::UInt32, TYPESTRING("index"), 1> LoadIndex;
typedef Protobuf::Field<Protobuf::Bool, TYPESTRING("active"), 4> LoadActive;
typedef Protobuf::Message<TYPESTRING("DelaySlotInfo"), LoadIndex, LoadActive> Load;
typedef Protobuf::MessageField<Load, TYPESTRING("delay_slot_info_1"), 14> Load1;
typedef Protobuf::MessageField<Load, TYPESTRING("delay_slot_info_2"), 15> Load2;
typedef Protobuf::Field<Protobuf::UInt32, TYPESTRING("current_delayed_load"), 16> CurrentLoad;
typedef Protobuf::Message<TYPESTRING("Registers"), Load1, Load2, CurrentLoad> CPU;
typedef Protobuf::MessageField<CPU, TYPESTRING("registers"), 4> CPUField;
typedef Protobuf::Message<TYPESTRING("SaveState"), CPUField, SerialField, CDField> Partial;

constexpr uint32_t c_far = 0x40000000;
constexpr uint32_t c_fifoSize = 2352;

class SaveStateBounds : public ::testing::Test {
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
        m_emulator->m_gpu = GPU::getSoft();
        ASSERT_EQ(m_emulator->m_gpu->init(nullptr), 0);
        m_emulator->m_sio->writeCtrl16(0x0007);  // TX enable, /SEL, RX enable, port 1
    }
    void TearDown() override {
        if (m_emulator) {
            if (m_emulator->m_gpu) m_emulator->m_gpu->shutdown();
            m_emulator->m_cpu->psxShutdown();
            m_emulator->m_mem->shutdown();
            m_emulator.reset();
        }
        g_emulator = m_oldEmulator;
        g_system = m_oldSystem;
    }

    // Later values of a field win, so what `damage` holds replaces what a good state has.
    void loadDamaged(const Partial& damage) {
        Protobuf::OutSlice slice;
        damage.serialize(&slice);
        ASSERT_TRUE(SaveStates::load(SaveStates::save() + slice.finalize()));
    }
    Partial current() {
        const std::string data = SaveStates::save();
        Partial ret;
        Protobuf::InSlice slice(reinterpret_cast<const uint8_t*>(data.data()), data.size());
        ret.deserialize(&slice, 0);
        return ret;
    }
    void send(uint8_t value) {
        m_emulator->m_sio->write8(value);
        m_emulator->m_sio->transmitterCallback();  // starts the byte
        m_emulator->m_sio->transmitterCallback();  // and ends it
    }
    void cardAt(uint8_t command, uint16_t ticks, uint16_t sector, uint32_t offset) {
        Partial damage;
        auto& sio = damage.get<SerialField>();
        sio.get<CurrentDevice>().value = 0x81;
        sio.get<CurrentCommand>().value = command;
        sio.get<CommandTicks>().value = ticks;
        sio.get<Sector>().value = sector;
        sio.get<DataOffset>().value = offset;
        loadDamaged(damage);
        // The damage did reach the card: this is not a load that dropped it.
        ASSERT_EQ(current().get<SerialField>().get<CommandTicks>().value, ticks);
        ASSERT_EQ(current().get<SerialField>().get<CurrentCommand>().value, command);
    }

    Tests::TestSystem m_system;
    System* m_oldSystem = nullptr;
    Emulator* m_oldEmulator = nullptr;
    std::unique_ptr<Emulator> m_emulator;
};

}  // namespace

TEST_F(SaveStateBounds, CDRomDataFIFO) {
    Partial damage;
    damage.get<CDField>().get<FIFOIndex>().value = c_far;
    damage.get<CDField>().get<FIFOSize>().value = c_far + 1;
    damage.get<CDField>().get<FIFOPending>().value = c_far;
    loadDamaged(damage);
    const auto after = current();
    EXPECT_LE(after.get<CDField>().get<FIFOSize>().value, c_fifoSize);
    EXPECT_LE(after.get<CDField>().get<FIFOPending>().value, c_fifoSize);
    EXPECT_LE(after.get<CDField>().get<FIFOIndex>().value, after.get<CDField>().get<FIFOSize>().value);
    m_emulator->m_cdrom->read2();
    m_emulator->m_cdrom->dma(0x10000, 0x200, 0x11000000);
}

TEST_F(SaveStateBounds, CDRomDataFIFOKeepsAGoodState) {
    Partial good;
    good.get<CDField>().get<FIFOIndex>().value = 0x10;
    good.get<CDField>().get<FIFOSize>().value = 0x800;
    good.get<CDField>().get<FIFOPending>().value = 0x924;
    loadDamaged(good);
    const auto after = current();
    EXPECT_EQ(after.get<CDField>().get<FIFOIndex>().value, 0x10u);
    EXPECT_EQ(after.get<CDField>().get<FIFOSize>().value, 0x800u);
    EXPECT_EQ(after.get<CDField>().get<FIFOPending>().value, 0x924u);
}

TEST_F(SaveStateBounds, DelayedLoads) {
    Partial damage;
    auto& cpu = damage.get<CPUField>();
    cpu.get<Load1>().get<LoadIndex>().value = c_far;
    cpu.get<Load1>().get<LoadActive>().value = true;
    cpu.get<Load2>().get<LoadIndex>().value = 31;
    cpu.get<Load2>().get<LoadActive>().value = true;
    cpu.get<CurrentLoad>().value = c_far + 1;
    loadDamaged(damage);
    const auto after = current().get<CPUField>();
    EXPECT_EQ(after.get<CurrentLoad>().value, 1u);
    EXPECT_FALSE(after.get<Load1>().get<LoadActive>().value);
    EXPECT_LT(after.get<Load1>().get<LoadIndex>().value, 32u);
    EXPECT_TRUE(after.get<Load2>().get<LoadActive>().value);
    EXPECT_EQ(after.get<Load2>().get<LoadIndex>().value, 31u);
}

TEST_F(SaveStateBounds, PadBuffer) {
    Partial damage;
    auto& sio = damage.get<SerialField>();
    sio.get<CurrentDevice>().value = 0x01;
    sio.get<PadState>().value = Pads::PAD_STATE_READ_DATA;
    sio.get<BufferIndex>().value = c_far;
    sio.get<BufferMaxIndex>().value = c_far - 1;
    loadDamaged(damage);
    EXPECT_LT(current().get<SerialField>().get<BufferIndex>().value, 0x1010u);
    send(0);
    EXPECT_LT(current().get<SerialField>().get<BufferIndex>().value, 0x1010u);
}

TEST_F(SaveStateBounds, CardWrite) {
    cardAt(0x57, 5, 0, c_far);
    send(0xaa);
    EXPECT_EQ(current().get<SerialField>().get<CommandTicks>().value, 6u);
}

TEST_F(SaveStateBounds, CardWriteCommit) {
    cardAt(0x57, 135, 0xffff, 0);
    send(0);
    EXPECT_EQ(current().get<SerialField>().get<CommandTicks>().value, 136u);
}

TEST_F(SaveStateBounds, CardRead) {
    cardAt(0x52, 8, 0, c_far);
    send(0);
    EXPECT_EQ(current().get<SerialField>().get<CommandTicks>().value, 9u);
}

TEST_F(SaveStateBounds, SoundRamAndCaptureBuffer) {
    auto* spu = m_emulator->m_spu.get();
    spu->init();
    auto state = std::make_unique<SaveStates::SPU>();
    spu->save(*state);
    state->get<SaveStates::CBStartIndex>().value = c_far;
    state->get<SaveStates::CBEndIndex>().value = -1;
    auto& bad = state->get<SaveStates::EnvelopeCheckpoints>().value[3];
    for (auto* v : {&bad.get<SaveStates::ECPBlock>().value, &bad.get<SaveStates::ECPLoop>().value,
                    &bad.get<SaveStates::ECPKeyOnBlock>().value, &bad.get<SaveStates::ECPKeyOnLoop>().value}) {
        *v = c_far;
    }
    auto& good = state->get<SaveStates::EnvelopeCheckpoints>().value[4];
    good.get<SaveStates::ECPBlock>().value = 0x7fff0;
    good.get<SaveStates::ECPLoop>().value = 0x1010;
    spu->load(*state);

    auto after = std::make_unique<SaveStates::SPU>();
    spu->save(*after);
    for (int32_t index : {after->get<SaveStates::CBStartIndex>().value, after->get<SaveStates::CBEndIndex>().value}) {
        EXPECT_GE(index, 0);
        EXPECT_LT(index, 16384);
    }
    // Either inside sound RAM, or one of the two values that say there is no address.
    auto valid = [](uint32_t v) { return (v < 512 * 1024) || (v >= UINT32_MAX - 1); };
    const auto& cp = after->get<SaveStates::EnvelopeCheckpoints>().value[3];
    EXPECT_TRUE(valid(cp.get<SaveStates::ECPBlock>().value));
    EXPECT_TRUE(valid(cp.get<SaveStates::ECPLoop>().value));
    EXPECT_TRUE(valid(cp.get<SaveStates::ECPKeyOnBlock>().value));
    EXPECT_TRUE(valid(cp.get<SaveStates::ECPKeyOnLoop>().value));
    const auto& kept = after->get<SaveStates::EnvelopeCheckpoints>().value[4];
    EXPECT_EQ(kept.get<SaveStates::ECPBlock>().value, 0x7fff0u);
    EXPECT_EQ(kept.get<SaveStates::ECPLoop>().value, 0x1010u);
}

// What is left is still bigger than the main RAM, and reads fine.
TEST_F(SaveStateBounds, StateWithoutRamIsRefused) {
    const std::string state = SaveStates::save();
    std::string cut;
    bool found = false;
    for (size_t i = 0; i < state.size();) {
        auto varInt = [&]() {
            uint64_t value = 0;
            unsigned shift = 0;
            uint8_t byte;
            do {
                byte = state.at(i++);
                value |= uint64_t(byte & 0x7f) << shift;
                shift += 7;
            } while (byte & 0x80);
            return value;
        };
        const size_t start = i;
        const uint64_t field = varInt() >> 3;
        const uint64_t size = varInt();
        i += size;
        if (field == SaveStates::MemoryField::fieldNumber) {
            found = true;
        } else {
            cut += state.substr(start, i - start);
        }
    }
    ASSERT_TRUE(found);
    ASSERT_GT(cut.size(), 0x200000u);
    auto& regs = g_emulator->m_cpu->m_regs;
    regs.GPR.n.s0 = 0x12345678;
    EXPECT_FALSE(SaveStates::load(cut));
    EXPECT_EQ(regs.GPR.n.s0, 0x12345678u);
    EXPECT_TRUE(SaveStates::load(state));
}

// Call stacks say whether calls are missing from them, and a state brings that along with them.
TEST_F(SaveStateBounds, CallStacksStayAsCompleteAsTheyWere) {
    auto& callStacks = *g_emulator->m_callStacks;
    const std::string fresh = SaveStates::save();
    callStacks.offsetSP(0x801ffff0, -32);
    const std::string complete = SaveStates::save();
    callStacks.setTracking(false);
    callStacks.setTracking(true);
    ASSERT_FALSE(callStacks.complete());
    const std::string incompleteAndEmpty = SaveStates::save();
    callStacks.offsetSP(0x801ffff0, -32);
    const std::string incomplete = SaveStates::save();

    for (const auto* state : {&fresh, &incomplete, &complete, &incompleteAndEmpty}) {
        ASSERT_TRUE(SaveStates::load(*state));
        EXPECT_EQ(callStacks.complete(), state == &fresh || state == &complete);
        EXPECT_EQ(callStacks.getCallstacks().empty(), state == &fresh || state == &incompleteAndEmpty);
    }

    // From before they said so, having any is what counts. This is has_complete = false, in the field callstacks.
    const std::string end("\x72\x02\x20\x00", 4);
    ASSERT_TRUE(SaveStates::load(fresh + end));
    EXPECT_FALSE(callStacks.complete());
    ASSERT_TRUE(SaveStates::load(incomplete + end));
    EXPECT_TRUE(callStacks.complete());
}
