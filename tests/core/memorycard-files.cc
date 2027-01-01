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

// What the memory card manager does with the files on a card.

#include <stdint.h>
#include <string.h>

#include <memory>
#include <string>

#include "core/psxemulator.h"
#include "core/sio.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "tests/test-system.h"

namespace {

using McdBlock = PCSX::SIO::McdBlock;

class MemoryCardFiles : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldSystem = PCSX::g_system;
        m_oldEmulator = PCSX::g_emulator;
        PCSX::g_system = &m_system;
        m_emulator = std::make_unique<PCSX::Emulator>();
        PCSX::g_emulator = m_emulator.get();
        for (int card : {1, 2}) {
            memset(sio().getMcdData(card), 0, PCSX::SIO::c_cardSize);
            for (int block = 1; block < 16; block++) setFrame(card, block, 0xa0, 0xffff, "");
        }
    }
    void TearDown() override {
        m_emulator.reset();
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
    }
    PCSX::SIO& sio() { return *m_emulator->m_sio; }
    uint8_t* frame(int card, int block) {
        return reinterpret_cast<uint8_t*>(sio().getMcdData(card)) + block * PCSX::SIO::c_sectorSize;
    }
    // next counts from 0, and ffffh is none
    void setFrame(int card, int block, uint8_t state, uint16_t next, const char* name) {
        uint8_t* f = frame(card, block);
        memset(f, 0, 0x80);
        f[0] = state;
        f[8] = next & 0xff;
        f[9] = next >> 8;
        strncpy(reinterpret_cast<char*>(f + 10), name, 20);
        for (unsigned i = 0; i < 0x7f; i++) f[0x7f] ^= f[i];
    }
    void setTitle(int card, int block, const std::string& title) {
        char* data = sio().getMcdData(card) + block * PCSX::SIO::c_blockSize;
        memcpy(data, "SC\x11\1", 4);
        memcpy(data + 4, title.data(), title.size());
    }
    McdBlock info(int card, int block) {
        McdBlock ret;
        sio().getMcdBlockInfo(card, block, ret);
        return ret;
    }

    PCSX::Tests::TestSystem m_system;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
    std::unique_ptr<PCSX::Emulator> m_emulator;
};

}  // namespace

TEST_F(MemoryCardFiles, TitleEndsWhereItEnds) {
    setFrame(1, 1, 0x51, 0xffff, "BASLUS-00000SAVE");
    // "AB 1" in Shift-JIS
    setTitle(1, 1, std::string("\x82\x60\x82\x61\x81\x40\x82\x50", 8));
    EXPECT_EQ(info(1, 1).titleAscii, "AB 1");
    EXPECT_EQ(info(1, 1).titleUtf8, "\xef\xbc\xa1\xef\xbc\xa2\xe3\x80\x80\xef\xbc\x91");

    // all 32 characters, and what comes after them isn't part of it
    std::string full;
    for (unsigned i = 0; i < 32; i++) full += "\x82\x60";
    setTitle(1, 1, full + std::string(32, '\x42'));
    EXPECT_EQ(info(1, 1).titleAscii, std::string(32, 'A'));
}

TEST_F(MemoryCardFiles, TitleInPlainAscii) {
    setFrame(1, 1, 0x51, 0xffff, "BASLUS-00000SAVE");
    setTitle(1, 1, "Save 1");
    EXPECT_EQ(info(1, 1).titleAscii, "Save 1");
    EXPECT_EQ(info(1, 1).titleUtf8, "Save 1");
}

// An erased block looks like one of a card that was just formatted.
TEST_F(MemoryCardFiles, EraseFreesEveryBlock) {
    setFrame(1, 3, 0x51, 4, "BASLUS-00000SAVE");
    setFrame(1, 5, 0x53, 0xffff, "");
    sio().eraseMcdFile(1, 3);
    for (int block : {3, 5}) EXPECT_EQ(memcmp(frame(1, block), frame(1, 1), 0x80), 0) << block;
    EXPECT_EQ(sio().getFreeSpace(1), 15u);
}

// A damaged directory: the file goes on in a free block, or in itself.
TEST_F(MemoryCardFiles, EraseWithABrokenChain) {
    setFrame(1, 1, 0x51, 1, "BASLUS-00000SAVE");
    EXPECT_NO_THROW(sio().eraseMcdFile(1, 1));
    EXPECT_EQ(sio().getFreeSpace(1), 15u);
    setFrame(1, 1, 0x51, 1, "BASLUS-00000SAVE");
    setFrame(1, 2, 0x53, 0, "");
    EXPECT_NO_THROW(sio().eraseMcdFile(1, 1));
    EXPECT_EQ(sio().getFreeSpace(1), 15u);
    EXPECT_NO_THROW(sio().eraseMcdFile(1, 7));
}

TEST_F(MemoryCardFiles, CopyOfAFileThatIsThere) {
    setFrame(1, 1, 0x51, 1, "BASLUS-00000SAVE");
    setFrame(1, 2, 0x53, 0xffff, "");
    setFrame(2, 1, 0x51, 0xffff, "BASLUS-00000OTHER");
    EXPECT_TRUE(sio().copyMcdFile(info(1, 1)));
    EXPECT_EQ(sio().getFreeSpace(2), 12u);
    EXPECT_EQ(info(2, 2).name, "SAVE");
    EXPECT_EQ(info(2, 2).nextBlock, 3);
    // A game would only ever find the first of two files with one name.
    EXPECT_FALSE(sio().copyMcdFile(info(1, 1)));
    EXPECT_EQ(sio().getFreeSpace(2), 12u);
}

// A copy that fails leaves the other card alone.
TEST_F(MemoryCardFiles, CopyWithABrokenChain) {
    setFrame(1, 1, 0x51, 1, "BASLUS-00000SAVE");
    setFrame(1, 2, 0x52, 0, "");
    const std::string before(sio().getMcdData(2), PCSX::SIO::c_cardSize);
    EXPECT_FALSE(sio().copyMcdFile(info(1, 1)));
    EXPECT_EQ(memcmp(before.data(), sio().getMcdData(2), PCSX::SIO::c_cardSize), 0);
}
