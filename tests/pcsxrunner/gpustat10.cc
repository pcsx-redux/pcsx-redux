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

#include <cstdlib>

#include "gtest/gtest.h"
#include "main/main.h"

// A textured polygon loads GPUSTAT bits 0-8 from its texpage; bits 9-10 keep their GP0(E1h)
// values, as measured on v0 and v2 GPUs. ret == 0 means every check in the guest passed.
TEST(GPUSTAT10, Interpreter) {
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                        "-loadexe", "src/mips/tests/gpu/gpustat-texpage-bits/gpustat-texpage-bits.ps-exe");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}

TEST(GPUSTAT10, Dynarec) {
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-dynarec",
                        "-loadexe", "src/mips/tests/gpu/gpustat-texpage-bits/gpustat-texpage-bits.ps-exe");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}

// A textured polygon culled by the size limit still loads its texpage: GPUSTAT bits 0-8 and the
// page a later sprite samples follow it, as measured on SCPH-1000, SCPH-1001, SCPH-5501 and SCPH-7001.
TEST(GPUSTAT10, CulledPolygonLoadsTexpage) {
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                        "-softgpu", "-dofile", "tests/lua/gpu-culled-poly-tpage.lua");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}

// The OpenGL renderer needs a GL context, so these run with the GUI and only on Linux, where CI runs the suite
// under xvfb. Without a display they are skipped.
#if defined(__linux__)
static int runOpenGL(const char* exe) {
    MainInvoker invoker("-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter", "-openglgpu",
                        "-loadexe", exe);
    return invoker.invoke();
}

TEST(GPUSTAT10, OpenGL) {
    if (!std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY")) GTEST_SKIP() << "no display";
    EXPECT_EQ(runOpenGL("src/mips/tests/gpu/gpustat-texpage-bits/gpustat-texpage-bits.ps-exe"), 0);
}

// Every GP0(E1h)..(E6h) and GP1 bit GPUSTAT reads back.
TEST(GPUSTAT10, OpenGLCommands) {
    if (!std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY")) GTEST_SKIP() << "no display";
    EXPECT_EQ(runOpenGL("src/mips/tests/gpu/command/gpu-command.ps-exe"), 0);
}
#endif
