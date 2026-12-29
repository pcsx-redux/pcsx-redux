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

static bool haveDisplay() { return std::getenv("DISPLAY") || std::getenv("WAYLAND_DISPLAY"); }

// The overdraw counts come from the GPU logger's heatmaps, which need the OpenGL context of the GUI, so this
// runs without -no-ui.
TEST(GPULogger, OverdrawKindsAndRewind) {
    if (!haveDisplay()) GTEST_SKIP() << "no display";
    MainInvoker invoker("-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-no-gui-log", "-interpreter",
                        "-dofile", "tests/lua/gpulogger-overdraw.lua");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}
