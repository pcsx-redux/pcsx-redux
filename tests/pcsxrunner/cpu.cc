/***************************************************************************
 *   Copyright (C) 2021 PCSX-Redux authors                                 *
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

#include <cctype>
#include <string>

#include "gtest/gtest.h"
#include "main/main.h"

TEST(CPU, Interpreter) {
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                        "-luacov", "-loadexe", "src/mips/tests/cpu/cpu/cpu.ps-exe");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}

TEST(CPU, Dynarec) {
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-dynarec", "-luacov",
                        "-loadexe", "src/mips/tests/cpu/cpu/cpu.ps-exe");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}

// Each character that the program hands to the BIOS shows up once, however interrupts fall.
static void putcharWithInterrupts(const char* cpu) {
    MainInvoker invoker("-no-ui", "-run", "-stdout", "-bios", "src/mips/openbios/openbios.bin", "-testmode", cpu,
                        "-dofile", "tests/lua/bios-putchar.lua");
    ::testing::internal::CaptureStdout();
    int ret = invoker.invoke();
    auto output = ::testing::internal::GetCapturedStdout();
    EXPECT_EQ(ret, 0);
    std::string expected;
    for (unsigned i = 0; i < 20000; i++) expected += char('0' + i % 10);
    auto start = output.find("0123456789");
    ASSERT_NE(start, std::string::npos) << output;
    while ((start > 0) && std::isdigit(static_cast<unsigned char>(output[start - 1]))) start--;
    auto end = output.find_first_not_of("0123456789", start);
    auto digits = output.substr(start, end - start);
    EXPECT_EQ(digits.size(), expected.size());
    EXPECT_TRUE(digits == expected);
}

TEST(CPU, PutcharWithInterruptsInterpreter) { putcharWithInterrupts("-interpreter"); }

TEST(CPU, PutcharWithInterruptsDynarec) { putcharWithInterrupts("-dynarec"); }
