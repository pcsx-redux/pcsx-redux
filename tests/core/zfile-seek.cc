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
#include <string.h>

#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "support/file.h"
#include "support/zfile.h"

namespace {

// Bytes that deflate poorly, so the compressed stream spans several 1 KiB input blocks.
std::vector<uint8_t> makePlain(size_t size) {
    std::vector<uint8_t> plain(size);
    uint32_t x = 0x12345678;
    for (auto& b : plain) {
        x = x * 1664525 + 1013904223;
        b = x >> 24;
    }
    return plain;
}

template <typename Mode>
PCSX::IO<PCSX::File> compress(const std::vector<uint8_t>& plain, Mode mode) {
    PCSX::IO<PCSX::File> out(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    {
        PCSX::IO<PCSX::File> z(new PCSX::ZWriter(out, mode));
        z->write(plain.data(), plain.size());
        z->close();
    }
    out->rSeek(0, SEEK_SET);
    return out;
}

void expectAt(PCSX::IO<PCSX::File>& z, const std::vector<uint8_t>& plain, size_t pos, size_t len) {
    std::vector<uint8_t> got(len);
    EXPECT_EQ(z->rSeek(pos, SEEK_SET), ssize_t(pos));
    ASSERT_EQ(z->read(got.data(), len), ssize_t(len));
    EXPECT_EQ(0, memcmp(got.data(), plain.data() + pos, len)) << "at " << pos;
    EXPECT_EQ(z->rTell(), ssize_t(pos + len));
}

}  // namespace

// A backward seek restarts inflate from the start of the compressed stream.
TEST(ZReaderSeek, BackwardRaw) {
    auto plain = makePlain(8192);
    auto packed = compress(plain, PCSX::ZWriter::RAW);
    ASSERT_GT(packed->size(), 2048u);
    PCSX::IO<PCSX::File> z(new PCSX::ZReader(packed, plain.size(), PCSX::ZReader::RAW));
    expectAt(z, plain, 6000, 100);
    expectAt(z, plain, 10, 100);
    expectAt(z, plain, 7000, 100);
}

// The same with a gzip header, which the reader detects on the restart as it did the first time.
TEST(ZReaderSeek, BackwardGzip) {
    auto plain = makePlain(8192);
    auto packed = compress(plain, PCSX::ZWriter::GZIP);
    PCSX::IO<PCSX::File> z(new PCSX::ZReader(packed, plain.size()));
    expectAt(z, plain, 5000, 64);
    expectAt(z, plain, 0, 64);
}

// readAt goes through a seek and back, so it must not disturb the cursor or the data.
TEST(ZReaderSeek, ReadAtThenRead) {
    auto plain = makePlain(8192);
    auto packed = compress(plain, PCSX::ZWriter::RAW);
    PCSX::IO<PCSX::File> z(new PCSX::ZReader(packed, plain.size(), PCSX::ZReader::RAW));
    expectAt(z, plain, 4000, 16);
    uint8_t b[16];
    ASSERT_EQ(z->readAt(b, 16, 100), 16);
    EXPECT_EQ(0, memcmp(b, plain.data() + 100, 16));
    std::vector<uint8_t> got(16);
    ASSERT_EQ(z->read(got.data(), 16), 16);
    EXPECT_EQ(0, memcmp(got.data(), plain.data() + 4016, 16));
}

// A seek before the start holds at 0, and past a known end holds at the end.
TEST(ZReaderSeek, Clamp) {
    auto plain = makePlain(4096);
    auto packed = compress(plain, PCSX::ZWriter::RAW);
    PCSX::IO<PCSX::File> z(new PCSX::ZReader(packed, plain.size(), PCSX::ZReader::RAW));
    EXPECT_EQ(z->rSeek(-1, SEEK_SET), 0);
    expectAt(z, plain, 0, 32);
    EXPECT_EQ(z->rSeek(-100, SEEK_CUR), 0);
    EXPECT_EQ(z->rSeek(10, SEEK_END), 4096);
    EXPECT_EQ(z->rSeek(-16, SEEK_END), 4080);
    std::vector<uint8_t> got(16);
    ASSERT_EQ(z->read(got.data(), 16), 16);
    EXPECT_EQ(0, memcmp(got.data(), plain.data() + 4080, 16));
}

// Empty stored blocks, enough for a whole input buffer of them, are not the end of the data.
TEST(ZReader, EmptyBlocksInTheMiddle) {
    auto stored = [](std::vector<uint8_t>& out, bool last, const std::string& data) {
        const uint8_t size = data.size();
        out.insert(out.end(), {uint8_t(last), size, 0, uint8_t(~size), 0xff});
        out.insert(out.end(), data.begin(), data.end());
    };
    std::vector<uint8_t> packed;
    stored(packed, false, "A");
    for (unsigned i = 0; i < 1000; i++) stored(packed, false, "");
    const std::string rest(99, 'B');
    stored(packed, true, rest);
    PCSX::IO<PCSX::File> in(new PCSX::BufferFile(packed.data(), packed.size()));
    PCSX::IO<PCSX::File> z(new PCSX::ZReader(in, 100, PCSX::ZReader::RAW));
    std::string got(100, 0);
    ASSERT_EQ(z->read(got.data(), got.size()), 100);
    EXPECT_EQ(got, "A" + rest);
    // The same on the way to a position.
    EXPECT_EQ(z->rSeek(50, SEEK_SET), 50);
    ASSERT_EQ(z->read(got.data(), 50), 50);
    EXPECT_EQ(got.substr(0, 50), rest.substr(0, 50));
}
