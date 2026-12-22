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

TEST(SIOBaudTimer, CarryOnFinishesTheCountInProgress) {
    // From sum 5 to sum 8, at every point of both passes
    for (unsigned at = 0; at < 5; at++) {
        SIOBaudTimer before;
        before.load(1000);
        SIOBaudTimer after = before;
        after.carryOn(1000 + at, 5, false);
        const unsigned load = at < 3 ? 3 : 5;
        for (unsigned i = at; i < load; i++) {
            EXPECT_EQ(after.value(1000 + i, 8, false), before.value(1000 + i, 5, false)) << at << " " << i;
        }
        for (unsigned i = 0; i < 8; i++) {
            EXPECT_EQ(after.value(1000 + load + i, 8, false), 4 - i % 4) << at << " " << i;
        }
        // Twice at the same cycle changes nothing
        SIOBaudTimer again = after;
        again.carryOn(1000 + at, 8, false);
        for (unsigned i = at; i < 12; i++) {
            EXPECT_EQ(again.value(1000 + i, 8, false), after.value(1000 + i, 8, false)) << at << " " << i;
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
