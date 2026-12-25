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

#include <stdint.h>

#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "gui/widgets/dynarec_disassembly.h"

#if defined(__x86_64__) || defined(_M_X64)

namespace {

std::vector<std::string> list(const std::vector<PCSX::R3000Acpu::HostCode>& parts) {
    PCSX::Widgets::HostCodeListing listing;
    EXPECT_TRUE(listing.load(parts));
    std::vector<std::string> ret;
    for (size_t i = 0; i < listing.size(); i++) ret.push_back(listing.line(i));
    return ret;
}

}  // namespace

TEST(HostCodeListing, JumpsNameTheOtherPart) {
    // jne to 1000h, ret
    const uint8_t hot[] = {0x0f, 0x85, 0xfa, 0x0f, 0x00, 0x00, 0xc3};
    // nop, jmp to 6
    const uint8_t cold[] = {0x90, 0xe9, 0x00, 0xf0, 0xff, 0xff};
    const auto lines = list({{hot, 0}, {{}, 0x800}, {cold, 0x1000}});
    ASSERT_EQ(lines.size(), 4);
    EXPECT_EQ(lines[0], "0x00000000:\t\tjne         \t0x1000");
    EXPECT_EQ(lines[1], "0x00000006:\t\tret         \t");
    EXPECT_EQ(lines[2], "0x00001000:\t\tnop         \t");
    EXPECT_EQ(lines[3], "0x00001001:\t\tjmp         \t6");
}

TEST(HostCodeListing, GoesOnAfterBytesThatAreNoInstruction) {
    // 06h is no instruction in 64-bit mode.
    const uint8_t code[] = {0x06, 0xc3};
    const auto lines = list({{code, 0x10}});
    ASSERT_EQ(lines.size(), 2);
    EXPECT_NE(lines[0].find(".byte"), std::string::npos) << lines[0];
    EXPECT_NE(lines[1].find("ret"), std::string::npos) << lines[1];
    // Cut in the middle of an instruction.
    const uint8_t cut[] = {0xc3, 0x0f, 0x85, 0xfa};
    EXPECT_GE(list({{cut, 0}}).size(), 2);
}

TEST(HostCodeListing, LoadsAgainAndClears) {
    const uint8_t code[] = {0x90, 0x90, 0xc3};
    PCSX::Widgets::HostCodeListing listing;
    ASSERT_TRUE(listing.load({{code, 0}}));
    ASSERT_TRUE(listing.load({{code, 0x20}}));
    EXPECT_EQ(listing.size(), 3);
    EXPECT_EQ(listing.codeSize(), 3);
    EXPECT_NE(listing.line(2).find("0x00000022"), std::string::npos);
    listing.clear();
    EXPECT_EQ(listing.size(), 0);
    EXPECT_EQ(listing.codeSize(), 0);
}

#endif
