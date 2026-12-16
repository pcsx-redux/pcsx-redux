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

// LZ4 decompression and the unrolled memory operation routines.

#define NUGGET_RUNNER(suite, name, path)                                                                              \
    TEST(suite, name##Interpreter) {                                                                                  \
        MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter", \
                            "-loadexe", "src/mips/tests/" path);                                                      \
        int ret = invoker.invoke();                                                                                   \
        EXPECT_EQ(ret, 0);                                                                                            \
    }                                                                                                                 \
    TEST(suite, name##Dynarec) {                                                                                      \
        MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-dynarec",     \
                            "-loadexe", "src/mips/tests/" path);                                                      \
        int ret = invoker.invoke();                                                                                   \
        EXPECT_EQ(ret, 0);                                                                                            \
    }

// The paths hold hyphens, so clang-format must not space them out.
// clang-format off
NUGGET_RUNNER(LibcRoutines, Lz4, "libc/lz4/lz4.ps-exe")
NUGGET_RUNNER(LibcRoutines, MemopsUnroll, "libc/memops-unroll/memops-unroll.ps-exe")
// clang-format on
