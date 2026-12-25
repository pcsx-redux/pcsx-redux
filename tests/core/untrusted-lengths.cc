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

// Lengths and counts that come from the other end of a connection, or from a file.

#include <stdint.h>

#include <memory>
#include <stdexcept>
#include <string>

#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/sio1.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "support/file.h"
#include "support/protobuf.h"
#include "support/slice.h"
#include "tests/test-system.h"

using namespace PCSX;

static void decode(const std::string& bytes) {
    SIOPayload payload;
    Protobuf::InSlice slice(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
    payload.deserialize(&slice, 0);
}

// Field 3, unknown, and then field 1 (data_transfer), each with a length of 2^64 - 11: past the end by far, and
// back to the start once it is added to the position.
TEST(UntrustedLengths, ProtobufLengthThatWraps) {
    const std::string length("\xf5\xff\xff\xff\xff\xff\xff\xff\xff\x01", 10);
    EXPECT_THROW(decode("\x1a" + length), Protobuf::OutOfBoundError);
    EXPECT_THROW(decode("\x0a" + length), Protobuf::OutOfBoundError);
}

TEST(UntrustedLengths, ProtobufEndlessVarInt) {
    EXPECT_THROW(decode("\x0a" + std::string(20, '\x80') + std::string(1, '\0')), Protobuf::OutOfBoundError);
}

TEST(UntrustedLengths, SliceDoesNotWrap) {
    // Never read: the check comes first.
    uint8_t byte = 0;
    Slice big, more;
    big.borrow(&byte, 0xffffff80u);
    more.borrow(&byte, 0x100);
    EXPECT_THROW(big.concatenate(more), std::length_error);
    EXPECT_EQ(big.size(), 0xffffff80u);
}

// What the peer sent, and nowhere to send anything.
struct Received : public Fifo {
    Received(const std::string& bytes) {
        Slice slice;
        slice.copy(bytes);
        pushSlice(std::move(slice));
    }
    ssize_t write(const void*, size_t size) override { return size; }
    void write(Slice&&) override {}
};

// A peer that leaves in the middle of a message does not take the first bytes of the next one with it.
TEST(UntrustedLengths, SIO1StartsOverWithEachPeer) {
    Protobuf::OutSlice out;
    SIOPayload{DataTransfer{}, FlowControl{true, false}, PeerClock{}}.serialize(&out);
    const std::string message = out.finalize();
    ASSERT_FALSE(message.empty());

    System* const oldSystem = g_system;
    Emulator* const oldEmulator = g_emulator;
    Tests::TestSystem system;
    g_system = &system;
    auto emulator = std::make_unique<Emulator>();
    g_emulator = emulator.get();
    emulator->settings.get<Emulator::SettingDynarec>().value = false;
    ASSERT_NE(emulator->m_mem->init(), -1);
    ASSERT_TRUE(R3000Acpu::psxInit());

    SIO1& sio1 = *emulator->m_sio1;
    sio1.m_regs = {};
    sio1.setFifo(new Received({char(200), 0}));
    sio1.poll();

    sio1.m_regs.status = 0x100;  // CTS
    sio1.setFifo(new Received(char(message.size()) + message));
    sio1.poll();
    EXPECT_EQ(sio1.m_regs.status & 0x180, 0x80u);  // DSR on, CTS off

    emulator->m_mem->shutdown();
    emulator.reset();
    g_emulator = oldEmulator;
    g_system = oldSystem;
}
