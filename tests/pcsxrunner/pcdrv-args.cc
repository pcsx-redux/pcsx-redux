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

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>

#include "gtest/gtest.h"
#include "main/main.h"
#include "tests/core/make-zip.h"

TEST(PCdrvArgs, Interpreter) {
    MainInvoker invoker("-no-ui", "-run", "-pcdrv", "-bios", "src/mips/openbios/openbios.bin", "-testmode",
                        "-interpreter", "-guestarg", "hello", "-guestarg", "two words", "-loadexe",
                        "src/mips/tests/tooling/pcdrv-args/pcdrv-args.ps-exe");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}

TEST(PCdrvArgs, Dynarec) {
    MainInvoker invoker("-no-ui", "-run", "-pcdrv", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-dynarec",
                        "-guestarg", "hello", "-guestarg", "two words", "-loadexe",
                        "src/mips/tests/tooling/pcdrv-args/pcdrv-args.ps-exe");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}

// The program and its PCdrv directory out of one archive.
TEST(PCdrvArgs, InAnArchive) {
    std::ifstream file("src/mips/tests/tooling/pcdrv-args/pcdrv-args.ps-exe", std::ios::binary);
    const std::string exe(std::istreambuf_iterator<char>(file), {});
    auto zip = PCSX::Tests::makeZip({{"dir/pcdrv-args.ps-exe", exe, true}});
    std::ofstream("pcdrv-args.zip", std::ios::binary) << zip->readStringAt(zip->size(), 0);
    MainInvoker invoker("-no-ui", "-run", "-pcdrv", "-pcdrvbase", "pcdrv-args.zip/dir", "-bios",
                        "src/mips/openbios/openbios.bin", "-testmode", "-interpreter", "-guestarg", "hello",
                        "-guestarg", "two words", "-loadexe", "pcdrv-args.zip/dir/pcdrv-args.ps-exe");
    EXPECT_EQ(invoker.invoke(), 0);
    for (auto missing : {"pcdrv-args.zip/pcdrv-args.ps-exe", "pcdrv-args.zip/dir"}) {
        MainInvoker other("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-loadexe",
                          missing);
        EXPECT_NE(other.invoke(), 0) << missing;
    }
    MainInvoker noBase("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-pcdrvbase",
                       "pcdrv-args.zip/other", "-loadexe", "pcdrv-args.zip/dir/pcdrv-args.ps-exe");
    EXPECT_NE(noBase.invoke(), 0);
    std::error_code ec;
    std::filesystem::remove("pcdrv-args.zip", ec);
}

TEST(PCdrvProbeOff, Interpreter) {
    MainInvoker invoker("-no-ui", "-run", "-no-pcdrv", "-bios", "src/mips/openbios/openbios.bin", "-testmode",
                        "-interpreter", "-loadexe", "src/mips/tests/tooling/pcdrv-probe-off/pcdrv-probe-off.ps-exe");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}

TEST(PCdrvProbeOff, Dynarec) {
    MainInvoker invoker("-no-ui", "-run", "-no-pcdrv", "-bios", "src/mips/openbios/openbios.bin", "-testmode",
                        "-dynarec", "-loadexe", "src/mips/tests/tooling/pcdrv-probe-off/pcdrv-probe-off.ps-exe");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}
