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

#include "core/siobaudtimer.h"
#include "gtest/gtest.h"

using PCSX::SIOBaudTimer;

TEST(SIOBaudTimer, OddSumAddsACycleToTheFirstPass) {
    SIOBaudTimer timer;
    timer.load(1000);
    const uint32_t expected[] = {2, 1, 0, 2, 1, 2, 1, 0, 2, 1};
    for (unsigned i = 0; i < 10; i++) EXPECT_EQ(timer.value(1000 + i, 5, false), expected[i]) << i;
}

TEST(SIOBaudTimer, CarryOnFinishesTheCountAndKeepsTheOrder) {
    // Against counting one cycle at a time, with the sum changing at every point of the first four
    // loads. As measured on SCPH-1001 and SCPH-5501, the two loads go on taking turns, and the first
    // one lasts a cycle more when the sum is odd as it runs out.
    const unsigned sums[][2] = {{5, 8}, {8, 5}, {9, 5}, {8, 4}, {5, 5}};
    for (const auto& s : sums) {
        for (unsigned at = 0; at < 2 * s[0]; at++) {
            SIOBaudTimer timer;
            timer.load(1000);
            unsigned sum = s[0], count = sum / 2;
            bool first = true;
            for (unsigned i = 0; i < 60; i++) {
                if (i == at) {
                    timer.carryOn(1000 + i, sum, false);
                    sum = s[1];
                    // Twice at the same cycle changes nothing
                    timer.carryOn(1000 + i, sum, false);
                    if (count == 0 && !(sum & 1)) {
                        first = false;
                        count = sum / 2;
                    }
                }
                EXPECT_EQ(timer.value(1000 + i, sum, false), count) << s[0] << "->" << s[1] << " " << at << " " << i;
                if (count > 1 || (count == 1 && first && (sum & 1))) {
                    count--;
                } else {
                    first = !first;
                    count = sum / 2;
                }
            }
        }
    }
}

TEST(SIOBaudTimer, NothingToLoad) {
    SIOBaudTimer timer;
    timer.load(1000);
    EXPECT_EQ(timer.value(1003, 0, false), 0u);
    EXPECT_EQ(timer.value(1003, 0, true), 0x1ffffdu);
}

TEST(SIOBaudTimer, HoldsWhenTheCycleCounterGoesBack) {
    SIOBaudTimer timer;
    timer.load(1000);
    EXPECT_EQ(timer.value(900, 256, false), 128u);
    EXPECT_EQ(timer.value(1001, 256, false), 127u);
}
