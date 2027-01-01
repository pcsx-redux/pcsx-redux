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

#include "core/disr3000a.h"
#include "gtest/gtest.h"
#include "main/main.h"

TEST(OddOpcodes, Interpreter) {
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                        "-dofile", "tests/lua/odd-opcodes.lua");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}

TEST(OddOpcodes, Dynarec) {
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-dynarec", "-dofile",
                        "tests/lua/odd-opcodes.lua");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}

TEST(OddOpcodes, Disassembler) {
    static constexpr struct {
        uint32_t code;
        const char* mnemonic;
    } cases[] = {
        {0x40021fff, "mfc0"},           {0x43ffffd0, "rfe"},  {0x42000010, "rfe"},
        {0x42000008, "*** Bad OP ***"}, {0x41800004, "bc0f"}, {0x49810004, "bc2t"},
        {0x4802302a, "mfc2"},           {0x48c22fff, "ctc2"}, {0x4a000000, "*** Bad OP ***"},
        {0x48222800, "*** Bad OP ***"},
    };
    for (auto& c : cases) {
        std::string s = PCSX::Disasm::asString(c.code, 0, 0x80010000);
        EXPECT_NE(s.find(std::string(": ") + c.mnemonic), std::string::npos) << s;
    }
    EXPECT_NE(PCSX::Disasm::asString(0x18890004, 0, 0x80010000).find("$t1"), std::string::npos);
    EXPECT_EQ(PCSX::Disasm::asString(0x18800004, 0, 0x80010000).find("$zero"), std::string::npos);
}

// A store through the register of the lui stores that address, which the short form would hide.
TEST(OddOpcodes, StoreOfItsOwnAddressIsNotShortened) {
    bool skipNext = false;
    // lui $v0, 0x8001 / sb $v0, 4($v0)
    EXPECT_NE(PCSX::Disasm::asString(0x3c028001, 0xa0420004, 0x80010000, &skipNext).find("lui"), std::string::npos);
    EXPECT_FALSE(skipNext);
    // lui $at, 0x8001 / sb $v0, 4($at)
    EXPECT_NE(PCSX::Disasm::asString(0x3c018001, 0xa0220004, 0x80010000, &skipNext).find("sb"), std::string::npos);
    EXPECT_TRUE(skipNext);
}

// slt + bne are shown as one blt. The branch is the second of the two, so its destination counts from there.
TEST(DisasmPseudo, BltGoesWhereItsBranchGoes) {
    constexpr uint32_t bne = 0x14200002;  // bne $at, $zero, +2
    bool skipNext = false;
    const std::string alone = PCSX::Disasm::asString(bne, 0, 0x80010004, &skipNext);
    EXPECT_NE(alone.find("0x80010010"), std::string::npos) << alone;
    for (uint32_t code : {0x0128082a, 0x0128082b}) {  // slt / sltu $at, $t1, $t0
        skipNext = false;
        const std::string line = PCSX::Disasm::asString(code, bne, 0x80010000, &skipNext);
        EXPECT_TRUE(skipNext);
        EXPECT_NE(line.find("blt"), std::string::npos) << line;
        EXPECT_NE(line.find("0x80010010"), std::string::npos) << line;
    }
}
