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

#include <string>

#include "gtest/gtest.h"
#include "support/file.h"
#include "support/stream-file.h"

// Reading past the end of a file through FileIStream stops with a short count and eofbit.
TEST(FileIStream, ReadPastEnd) {
    char data[] = "0123456789";
    PCSX::FileIStream is(new PCSX::BufferFile(data, 10));
    char out[16] = {};
    is.read(out, 16);
    EXPECT_EQ(is.gcount(), 10);
    EXPECT_TRUE(is.eof());
    EXPECT_EQ(std::string(out, 10), "0123456789");
}

// An empty file reads nothing.
TEST(FileIStream, EmptyFile) {
    PCSX::FileIStream is(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    char out[4] = {};
    is.read(out, 4);
    EXPECT_EQ(is.gcount(), 0);
    EXPECT_TRUE(is.eof());
}
