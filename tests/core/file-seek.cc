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

#include <stdio.h>

#include <filesystem>
#include <limits>
#include <string>

#include "gtest/gtest.h"
#include "support/file.h"
#include "support/mem4g.h"
#include "support/stream-file.h"

// SEEK_END adds the offset to the size, as fseek does: a negative offset lands before the end.
TEST(FileSeek, BufferFileSeekEnd) {
    char data[] = "0123456789";
    PCSX::IO<PCSX::File> f(new PCSX::BufferFile(data, 10));
    EXPECT_EQ(f->rSeek(-4, SEEK_END), 6);
    EXPECT_EQ(f->readString(4), "6789");
}

// A seek before the start holds at 0, for reading and for writing.
TEST(FileSeek, BufferFileNegative) {
    PCSX::IO<PCSX::File> f(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    f->write("abcdef", 6);
    EXPECT_EQ(f->rSeek(-1, SEEK_SET), 0);
    EXPECT_EQ(f->rSeek(2, SEEK_SET), 2);
    EXPECT_EQ(f->rSeek(-5, SEEK_CUR), 0);
    ASSERT_EQ(f->wSeek(-1, SEEK_SET), 0);
    f->write("X", 1);
    EXPECT_EQ(f->size(), 6);
    f->rSeek(0, SEEK_SET);
    EXPECT_EQ(f->readString(6), "Xbcdef");
}

// A write seek past the end stays where it was put, and the write grows the file to it.
TEST(FileSeek, BufferFileWritePastEnd) {
    PCSX::IO<PCSX::File> f(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    f->write("ab", 2);
    EXPECT_EQ(f->wSeek(2, SEEK_END), 4);
    f->write("c", 1);
    EXPECT_EQ(f->size(), 5);
}

// Offsets at either extreme of ssize_t clamp without wrapping.
TEST(FileSeek, ExtremeOffsets) {
    char data[] = "0123456789";
    PCSX::IO<PCSX::File> f(new PCSX::BufferFile(data, 10));
    f->rSeek(5, SEEK_SET);
    EXPECT_EQ(f->rSeek(std::numeric_limits<ssize_t>::min(), SEEK_CUR), 0);
    EXPECT_EQ(f->rSeek(std::numeric_limits<ssize_t>::max(), SEEK_END), 10);
    f->rSeek(5, SEEK_SET);
    EXPECT_EQ(f->rSeek(std::numeric_limits<ssize_t>::max(), SEEK_CUR), 10);
}

TEST(FileSeek, SubFile) {
    char data[] = "0123456789";
    PCSX::IO<PCSX::File> base(new PCSX::BufferFile(data, 10));
    PCSX::IO<PCSX::File> f(new PCSX::SubFile(base, 2, 6));
    EXPECT_EQ(f->rSeek(-2, SEEK_END), 4);
    EXPECT_EQ(f->readString(2), "67");
    EXPECT_EQ(f->rSeek(-1, SEEK_SET), 0);
    EXPECT_EQ(f->rSeek(100, SEEK_SET), 6);
}

TEST(FileSeek, Mem4G) {
    PCSX::IO<PCSX::File> f(new PCSX::Mem4G());
    EXPECT_EQ(size_t(f->rSeek(-16, SEEK_END)), f->size() - 16);
    EXPECT_EQ(f->rSeek(-1, SEEK_SET), 0);
    EXPECT_EQ(f->wSeek(-16, SEEK_END), f->rSeek(-16, SEEK_END));
}

// Every address is there, and what goes past the last one is cut.
TEST(FileSeek, Mem4GEnds) {
    PCSX::IO<PCSX::File> f(new PCSX::Mem4G());
    char out[8] = {};
    EXPECT_EQ(f->writeAt("abcd", 4, 0), 4);
    EXPECT_EQ(f->writeAt("efghij", 6, 0xfffffffc), 4);
    EXPECT_EQ(f->readAt(out, 4, 0), 4);
    EXPECT_EQ(f->readAt(out + 4, 4, 0xfffffffc), 4);
    EXPECT_EQ(std::string(out, 8), "abcdefgh");
}

// std::ios_base::end carries the same sign as fseek.
TEST(FileSeek, FileIStreamSeekEnd) {
    char data[] = "0123456789";
    PCSX::FileIStream is(new PCSX::BufferFile(data, 10));
    is.seekg(-3, std::ios_base::end);
    char out[4] = {};
    is.read(out, 3);
    EXPECT_EQ(is.gcount(), 3);
    EXPECT_EQ(std::string(out, 3), "789");
}

// PosixFile goes through fseek, and the in-memory files agree with it.
TEST(FileSeek, PosixFileAgrees) {
    auto path = std::filesystem::temp_directory_path() / "pcsx-redux-file-seek-test.bin";
    {
        PCSX::IO<PCSX::File> w(new PCSX::PosixFile(path, PCSX::FileOps::TRUNCATE));
        ASSERT_FALSE(w->failed());
        w->write("0123456789", 10);
    }
    {
        PCSX::IO<PCSX::File> r(new PCSX::PosixFile(path));
        ASSERT_FALSE(r->failed());
        EXPECT_EQ(r->rSeek(-4, SEEK_END), 6);
        EXPECT_EQ(r->readString(4), "6789");
    }
    std::filesystem::remove(path);
}

// A file can be larger than what a long holds on Windows. Nothing is written, so this doesn't fill the disk.
TEST(FileSeek, PosixFilePast2GB) {
    if (sizeof(ssize_t) < 8) GTEST_SKIP() << "offsets are 32 bits here";
    auto path = std::filesystem::temp_directory_path() / "pcsx-redux-file-seek-large-test.bin";
    {
        PCSX::IO<PCSX::File> f(new PCSX::PosixFile(path, PCSX::FileOps::TRUNCATE));
        ASSERT_FALSE(f->failed());
        const ssize_t target = ssize_t(3) * 1024 * 1024 * 1024;
        EXPECT_EQ(f->rSeek(target, SEEK_SET), target);
        EXPECT_EQ(f->wSeek(target + 1, SEEK_SET), target + 1);
        EXPECT_EQ(f->wSeek(-1, SEEK_CUR), target);
    }
    std::filesystem::remove(path);
}
