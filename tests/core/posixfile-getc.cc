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

#include "gtest/gtest.h"
#include "support/file.h"

namespace {

std::filesystem::path makeFile(const char* name) {
    auto path = std::filesystem::temp_directory_path() / name;
    PCSX::IO<PCSX::File> w(new PCSX::PosixFile(path, PCSX::FileOps::TRUNCATE));
    w->write("abcdef", 6);
    return path;
}

}  // namespace

// getc reads at the read pointer, wherever size() left the stdio cursor.
TEST(PosixFileGetc, AfterSize) {
    auto path = makeFile("pcsx-redux-getc-size.bin");
    {
        PCSX::IO<PCSX::File> f(new PCSX::PosixFile(path));
        ASSERT_FALSE(f->failed());
        EXPECT_EQ(f->getc(), 'a');
        EXPECT_EQ(f->size(), 6u);
        EXPECT_EQ(f->getc(), 'b');
        EXPECT_EQ(f->rTell(), 2);
    }
    std::filesystem::remove(path);
}

// And wherever a write left it.
TEST(PosixFileGetc, AfterWrite) {
    auto path = makeFile("pcsx-redux-getc-write.bin");
    {
        PCSX::IO<PCSX::File> f(new PCSX::PosixFile(path, PCSX::FileOps::READWRITE));
        ASSERT_FALSE(f->failed());
        EXPECT_EQ(f->getc(), 'a');
        f->wSeek(4, SEEK_SET);
        f->write("XY", 2);
        EXPECT_EQ(f->getc(), 'b');
        EXPECT_EQ(f->getc(), 'c');
        EXPECT_EQ(f->getc(), 'd');
        EXPECT_EQ(f->getc(), 'X');
    }
    std::filesystem::remove(path);
}

// Mixed with read(), getc continues from the same place.
TEST(PosixFileGetc, MixedWithRead) {
    auto path = makeFile("pcsx-redux-getc-read.bin");
    {
        PCSX::IO<PCSX::File> f(new PCSX::PosixFile(path));
        char b[2];
        ASSERT_EQ(f->read(b, 2), 2);
        EXPECT_EQ(f->getc(), 'c');
        f->rSeek(0, SEEK_SET);
        EXPECT_EQ(f->getc(), 'a');
    }
    std::filesystem::remove(path);
}
