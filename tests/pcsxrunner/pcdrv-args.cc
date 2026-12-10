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

#include "gtest/gtest.h"
#include "main/main.h"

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
