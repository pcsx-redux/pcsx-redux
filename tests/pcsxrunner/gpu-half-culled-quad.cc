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

// The size limit applies to each triangle of a quad on its own: with one of them over it, the other one still
// draws. tests/lua/gpu-half-culled-quad.lua covers every shading in both directions.
TEST(HalfCulledQuad, Soft) {
    MainInvoker invoker("-no-ui", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter", "-softgpu",
                        "-dofile", "tests/lua/gpu-half-culled-quad.lua");
    EXPECT_EQ(invoker.invoke(), 0);
}

// The OpenGL renderer needs a GL context, so this runs with the GUI and only on Linux, where CI runs the suite
// under xvfb. Without a display it is skipped.
#if defined(__linux__)
TEST(HalfCulledQuad, OpenGL) {
    if (!std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY")) GTEST_SKIP() << "no display";
    MainInvoker invoker("-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter", "-openglgpu", "-dofile",
                        "tests/lua/gpu-half-culled-quad.lua");
    EXPECT_EQ(invoker.invoke(), 0);
}
#endif

// The guest suite the silicon results come from: the same quads, and the texture page a culled polygon leaves.
TEST(HalfCulledQuad, TpageCullSuite) {
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                        "-softgpu", "-loadexe", "src/mips/tests/gpu/tpage-cull/gpu-tpage-cull.ps-exe");
    EXPECT_EQ(invoker.invoke(), 0);
}
