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

// GPU drawing time bills only the rows a 480i field skip leaves drawn.

#include "core/gpu.h"
#include "gtest/gtest.h"

namespace {

uint32_t bruteForce(int y0, int y1, int skipParity) {
    uint32_t n = 0;
    for (int y = y0; y < y1; y++) {
        if ((skipParity < 0) || (((y & 1) ^ skipParity) != 0)) n++;
    }
    return n;
}

}  // namespace

TEST(GpuFieldSkip, DrawnRowsMatchesTheRowSkipPredicate) {
    for (int skip = -1; skip <= 1; skip++) {
        for (int y0 = -5; y0 <= 6; y0++) {
            for (int y1 = y0 - 2; y1 <= y0 + 7; y1++) {
                EXPECT_EQ(PCSX::GPU::drawnRows(y0, y1, skip), bruteForce(y0, y1, skip))
                    << "y0=" << y0 << " y1=" << y1 << " skip=" << skip;
            }
        }
    }
}

TEST(GpuFieldSkip, OneRowOnTheSkippedParityCostsNoRows) {
    EXPECT_EQ(PCSX::GPU::drawnRows(100, 101, 0), 0u);
    EXPECT_EQ(PCSX::GPU::drawnRows(100, 101, 1), 1u);
    EXPECT_EQ(PCSX::GPU::drawnRows(0, 480, 0), 240u);
}
