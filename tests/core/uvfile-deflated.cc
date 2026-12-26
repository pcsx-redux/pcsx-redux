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

#include <stdint.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "gtest/gtest.h"
#include "support/uvfile.h"
#include "tests/core/make-zip.h"

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

namespace {

using namespace PCSX;

// Deflated members are read while they get decompressed.
class DeflatedMember : public ::testing::Test {
  protected:
    void SetUp() override {
        m_dir = std::filesystem::temp_directory_path() / ("pcsx-redux-deflated-test-" + std::to_string(::getpid()));
        std::filesystem::create_directories(m_dir);
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(m_dir, ec);
    }
    // Compresses badly, and is a few hundred reads of the archive long.
    static std::string contents() {
        std::string ret(20 * 1024 * 1024, '\0');
        uint32_t x = 1;
        for (auto& c : ret) {
            x = x * 1664525 + 1013904223;
            c = x >> 25;
        }
        return ret;
    }
    IO<UvFile> member(const std::string& packed, size_t size, size_t compressedSize = 0) {
        const auto path = m_dir / "member.bin";
        std::ofstream(path, std::ios::binary) << "front" << packed << "back";
        return IO<UvFile>(new UvFile(path, {5, compressedSize ? compressedSize : packed.size(), size}, path / "name"));
    }

    UvThreadOp::UvThread m_uvThread;
    std::filesystem::path m_dir;
};

}  // namespace

TEST_F(DeflatedMember, AnyOrder) {
    const auto plain = contents();
    auto file = member(Tests::deflated(plain), plain.size());
    ASSERT_FALSE(file->failed());
    EXPECT_EQ(file->filename(), m_dir / "member.bin" / "name");
    EXPECT_EQ(file->size(), plain.size());
    for (size_t at : {size_t(0), size_t(5000000), size_t(100), plain.size() - 1000, size_t(9999999)}) {
        EXPECT_EQ(file->readStringAt(1000, at), plain.substr(at, 1000)) << at;
    }
    // Past the end there is only what is there.
    char bytes[100];
    EXPECT_EQ(file->readAt(bytes, sizeof(bytes), plain.size() - 10), 10);
    EXPECT_EQ(file->readAt(bytes, sizeof(bytes), plain.size()), -1);
    file->rSeek(-4, SEEK_END);
    EXPECT_EQ(file->readString(4), plain.substr(plain.size() - 4));
    EXPECT_TRUE(file->eof());
    IO<File> other(file->dup());
    EXPECT_EQ(other->readStringAt(1000, 7777), plain.substr(7777, 1000));
    EXPECT_EQ(file->cacheProgress(), 1.0f);
}

TEST_F(DeflatedMember, ClosedTooSoon) {
    const auto plain = contents();
    const auto packed = Tests::deflated(plain);
    for (unsigned i = 0; i < 20; i++) {
        auto file = member(packed, plain.size());
        EXPECT_EQ(file->readStringAt(10, i * 100000), plain.substr(i * 100000, 10));
    }
}

// Whatever is wrong with it, a read comes back.
TEST_F(DeflatedMember, Damaged) {
    const auto plain = contents();
    auto packed = Tests::deflated(plain);
    char bytes[100];
    // The archive says it's longer than it is.
    EXPECT_EQ(member(packed, plain.size() + 1000)->readAt(bytes, sizeof(bytes), plain.size() + 100), -1);
    // Cut short.
    EXPECT_EQ(member(packed, plain.size(), packed.size() / 2)->readAt(bytes, sizeof(bytes), plain.size() - 200), -1);
    // More than deflate can do.
    auto large = member(packed, packed.size() * 2000);
    EXPECT_TRUE(large->failed());
    large->waitCache();
    EXPECT_EQ(large->readAt(bytes, sizeof(bytes), 0), -1);
    // Not deflate at all: a block of the type which doesn't exist.
    packed[0] = '\x07';
    auto file = member(packed, plain.size());
    EXPECT_EQ(file->readAt(bytes, sizeof(bytes), 0), -1);
    EXPECT_TRUE(file->failed());
    EXPECT_EQ(file->isEquivalent(m_dir / "member.bin"), std::optional<bool>(true));
    // Good up to somewhere.
    packed = Tests::deflated(plain);
    packed.replace(packed.size() / 2, 1000, std::string(1000, '\xff'));
    auto half = member(packed, plain.size());
    EXPECT_EQ(half->readAt(bytes, sizeof(bytes), plain.size() - 200), -1);
    EXPECT_FALSE(half->failed());
    EXPECT_EQ(half->size(), plain.size());
    half->rSeek(-4, SEEK_END);
    EXPECT_EQ(half->read(bytes, 4), -1);
    EXPECT_EQ(half->readStringAt(1000, plain.size() / 4), plain.substr(plain.size() / 4, 1000));
    // Nothing in it.
    auto empty = member(Tests::deflated(""), 0);
    EXPECT_FALSE(empty->failed());
    EXPECT_EQ(empty->readAt(bytes, sizeof(bytes), 0), -1);
}
