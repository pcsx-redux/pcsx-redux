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

// GTE instruction latency suites. Each exe asserts the interlock cycle counts the emulator models.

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
NUGGET_RUNNER(GTELatency, Base, "gte/latency/gte-latency.ps-exe")
NUGGET_RUNNER(GTELatency, Color, "gte/latency-color/gte-latency-color.ps-exe")
NUGGET_RUNNER(GTELatency, Dpc, "gte/latency-dpc/gte-latency-dpc.ps-exe")
NUGGET_RUNNER(GTELatency, Lzcs, "gte/latency-lzcs/gte-latency-lzcs.ps-exe")
NUGGET_RUNNER(GTELatency, Math, "gte/latency-math/gte-latency-math.ps-exe")
NUGGET_RUNNER(GTELatency, Misc, "gte/latency-misc/gte-latency-misc.ps-exe")
NUGGET_RUNNER(GTELatency, Mvmva, "gte/latency-mvmva/gte-latency-mvmva.ps-exe")
NUGGET_RUNNER(GTELatency, Perspective, "gte/latency-perspective/gte-latency-perspective.ps-exe")
NUGGET_RUNNER(GTELatency, Singles, "gte/latency-singles/gte-latency-singles.ps-exe")
// clang-format on
