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
#include <string>

#include "fmt/format.h"
#include "gtest/gtest.h"
#include "main/main.h"

// Drawing areas one pixel wide or high. Both edges belong to the area, so it still has that column or row. The counts
// are what the consoles draw (nugget's tests/gpu/raster/narrow-area).

static constexpr int c_primitives = 7;

// How many pixels each primitive of tests/lua/gpu-narrow-area.lua draws. One outside of the area counts as 1000.
static void checkArea(int x1, int y1, int x2, int y2, const int (&expected)[c_primitives]) {
    const auto path = std::filesystem::path(testing::TempDir()) / "narrow-area.txt";
    for (int primitive = 1; primitive <= c_primitives; primitive++) {
        SCOPED_TRACE(fmt::format("primitive {}", primitive));
        std::filesystem::remove(path);
        const auto call =
            fmt::format("narrowArea([==[{}]==], {}, {}, {}, {}, {})", path.generic_string(), primitive, x1, y1, x2, y2);
        MainInvoker invoker("-no-ui", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                            "-softgpu", "-dofile", "tests/lua/gpu-narrow-area.lua", "-exec", call.c_str());
        ASSERT_EQ(invoker.invoke(), 0);
        std::ifstream file(path);
        int drawn = 0;
        for (int y = 8; y < 64; y++) {
            for (int x = 16; x < 80; x++) {
                int value = -1;
                ASSERT_TRUE(file >> value) << "at " << x << ", " << y;
                if (value == 0) continue;
                drawn += (x >= x1 && x <= x2 && y >= y1 && y <= y2) ? 1 : 1000;
            }
        }
        EXPECT_EQ(drawn, expected[primitive - 1]);
    }
}

TEST(NarrowDrawingArea, TwoColumns) { checkArea(40, 20, 41, 30, {22, 22, 22, 22, 2, 11, 2}); }
TEST(NarrowDrawingArea, OneColumn) { checkArea(40, 20, 40, 30, {11, 11, 11, 11, 1, 11, 1}); }
TEST(NarrowDrawingArea, OneRow) { checkArea(30, 25, 50, 25, {21, 21, 21, 21, 21, 1, 1}); }
TEST(NarrowDrawingArea, OnePixel) { checkArea(40, 25, 40, 25, {1, 1, 1, 1, 1, 1, 1}); }
TEST(NarrowDrawingArea, RightEdgeBeforeLeft) { checkArea(41, 20, 40, 30, {}); }
TEST(NarrowDrawingArea, BottomEdgeAboveTop) { checkArea(30, 26, 50, 25, {}); }
