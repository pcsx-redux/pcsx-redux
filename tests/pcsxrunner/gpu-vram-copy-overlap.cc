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
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "fmt/format.h"
#include "gtest/gtest.h"
#include "main/main.h"

// GP0(80h) copies that overlap themselves. Consoles copy row by row from the top, and each row from left to right
// in pieces of 128 pixels, where a piece is read whole before it is written (nugget's tests/gpu/timing, readback of
// overlapping copies). tests/lua/gpu-vram-copy-overlap.lua uploads the pixels, copies them and dumps the result.

static constexpr int c_width = 300;
static constexpr int c_height = 6;

struct OverlapCase {
    int x, dx, dy, mask;
};

// The value a copied pixel has to have. The copy reads the uploaded value, unless one of the pixels it wrote before
// landed there.
static int expectedPixel(const OverlapCase& c, int row, int column) {
    const int fromRow = row - c.dy, fromColumn = column - c.dx;
    if (fromRow >= 0 && fromRow < c_height && fromColumn >= 0 && fromColumn < c_width) {
        const bool before = (fromRow < row) || ((fromRow == row) && (fromColumn / 128 < column / 128));
        if (before) return expectedPixel(c, fromRow, fromColumn);
    }
    return (row * 1000 + column + 1) | (c.mask ? 0x8000 : 0);
}

static std::filesystem::path outputPath(bool opengl) {
    return std::filesystem::path(testing::TempDir()) / (opengl ? "copy-overlap-gl.txt" : "copy-overlap-soft.txt");
}

static int runLua(const std::string& call, bool opengl) {
    std::filesystem::remove(outputPath(opengl));
    if (opengl) {
        MainInvoker invoker("-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter", "-openglgpu",
                            "-dofile", "tests/lua/gpu-vram-copy-overlap.lua", "-exec", call.c_str());
        return invoker.invoke();
    } else {
        MainInvoker invoker("-no-ui", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                            "-softgpu", "-dofile", "tests/lua/gpu-vram-copy-overlap.lua", "-exec", call.c_str());
        return invoker.invoke();
    }
}

static void checkCopy(const OverlapCase& c, bool opengl) {
    SCOPED_TRACE(fmt::format("x={} dx={} dy={} mask={}", c.x, c.dx, c.dy, c.mask));
    const auto path = outputPath(opengl);
    ASSERT_EQ(
        runLua(fmt::format("copyOverlap([==[{}]==], {}, {}, {}, {})", path.generic_string(), c.x, c.dx, c.dy, c.mask),
               opengl),
        0);
    std::ifstream file(path);
    for (int row = 0; row < c_height; row++) {
        int wrong = 0;
        std::string first;
        for (int column = 0; column < c_width; column++) {
            int value = -1;
            ASSERT_TRUE(file >> value) << "row " << row << " column " << column;
            const int expected = expectedPixel(c, row, column);
            if (value != expected && wrong++ == 0) first = fmt::format("{}: {}, not {}", column, value, expected);
        }
        EXPECT_EQ(wrong, 0) << "row " << row << ", first at column " << first;
    }
}

// A sprite drawn right after a copy into its texture page shows the copy.
static void checkTexture(bool opengl) {
    const auto path = outputPath(opengl);
    ASSERT_EQ(runLua(fmt::format("textureFromCopy([==[{}]==])", path.generic_string()), opengl), 0);
    std::ifstream file(path);
    int wrong = 0;
    for (int i = 1; i <= 256; i++) {
        int value = -1;
        ASSERT_TRUE(file >> value) << "pixel " << i;
        if (value != i) wrong++;
    }
    EXPECT_EQ(wrong, 0);
}

static const std::vector<OverlapCase> c_cases = {
    {100, 4, 0, 0},    // right, wrong from the second piece on
    {100, 100, 0, 0},  // right, by most of a piece
    {100, 130, 0, 0},  // right, by more than a piece
    {100, -4, 0, 0},   // left
    {100, 0, 1, 0},    // down, the first row all over
    {100, 0, 2, 0},    // down, two rows all over
    {100, 0, -1, 0},   // up
    {100, 5, 1, 0},    // down and right
    {100, -5, 3, 0},   // down and left
    {100, 4, 0, 1},    // right, setting bit 15
    {800, 4, 0, 0},    // right, past column 1023
};

TEST(VRAMCopyOverlap, Soft) {
    for (const auto& c : c_cases) checkCopy(c, false);
}

TEST(VRAMCopyOverlap, SoftTexture) { checkTexture(false); }

// The OpenGL renderer needs a GL context, so this runs with the GUI and only on Linux, where CI runs the suite under
// xvfb. Without a display it is skipped.
#if defined(__linux__)
TEST(VRAMCopyOverlap, OpenGL) {
    if (!std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY")) GTEST_SKIP() << "no display";
    for (const auto& c : c_cases) checkCopy(c, true);
}

TEST(VRAMCopyOverlap, OpenGLTexture) {
    if (!std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY")) GTEST_SKIP() << "no display";
    checkTexture(true);
}
#endif
