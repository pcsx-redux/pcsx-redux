/***************************************************************************
 *   Copyright (C) 2027 PCSX-Redux authors                                 *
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

// A Namco GunCon the way a game reads it. tests/lua/guncon.lua reaches the shared display block through POSIX
// shm_open and mmap, which Windows does not have.
TEST(Guncon, AimFromTheSharedBlock) {
#ifdef _WIN32
    GTEST_SKIP() << "guncon.lua needs POSIX shm_open/mmap";
#endif
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                        "-softgpu", "-shmdisplay", "-dofile", "tests/lua/guncon.lua");
    EXPECT_EQ(invoker.invoke(), 0);
}
