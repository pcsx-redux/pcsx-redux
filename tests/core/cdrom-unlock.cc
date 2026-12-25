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

#include "core/cdrom-unlock.h"

#include "gtest/gtest.h"

using Unlock = PCSX::CDRomUnlock;

static const std::string_view c_strings[] = {"", "Licensed by", "Sony", "Computer", "Entertainment", "of America", ""};

static void send(Unlock& unlock, unsigned from = 0, unsigned to = 7) {
    for (unsigned i = from; i < to; i++) unlock.command(0x50 + i, c_strings[i], "of America");
}

TEST(CDRomUnlock, Sequence) {
    Unlock unlock;
    send(unlock, 0, 6);
    EXPECT_FALSE(unlock.m_unlocked);
    send(unlock, 6, 7);
    EXPECT_TRUE(unlock.m_unlocked);
}

TEST(CDRomUnlock, EveryStepIsNeeded) {
    for (unsigned skipped = 0; skipped < 7; skipped++) {
        Unlock unlock;
        send(unlock, 0, skipped);
        send(unlock, skipped + 1);
        EXPECT_FALSE(unlock.m_unlocked) << skipped;
    }
}

TEST(CDRomUnlock, WrongRegion) {
    Unlock unlock;
    for (unsigned i = 0; i < 7; i++) unlock.command(0x50 + i, c_strings[i], "(Europe)");
    EXPECT_FALSE(unlock.m_unlocked);
}

TEST(CDRomUnlock, StartsOver) {
    Unlock unlock;
    send(unlock, 0, 3);
    send(unlock);
    EXPECT_TRUE(unlock.m_unlocked);
}

TEST(CDRomUnlock, LocksAgain) {
    Unlock unlock;
    send(unlock);
    unlock.command(0x57, "", "of America");
    EXPECT_FALSE(unlock.m_unlocked);
    send(unlock);
    unlock.command(0x53, "Computer", "of America");
    EXPECT_FALSE(unlock.m_unlocked);
    send(unlock);
    EXPECT_TRUE(unlock.m_unlocked);
}
