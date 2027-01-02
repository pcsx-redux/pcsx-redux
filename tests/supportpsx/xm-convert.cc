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

#include "supportpsx/xm-convert.h"

#include <stdint.h>

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "support/file.h"

namespace {

constexpr unsigned c_channels = 8;
constexpr unsigned c_patterns = 2;
constexpr unsigned c_rows = 64;

// An 8-channel module of two patterns where no two cells are the same. An FLT8 file stores each pattern
// as two 4-channel ones, the first four channels and then the others, and counts those in its order list.
PCSX::IO<PCSX::File> makeMod(std::string_view tag, bool split, std::vector<uint8_t> orders) {
    PCSX::IO<PCSX::File> file(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    auto zeroes = [&](unsigned count) {
        while (count--) file->write<uint8_t>(0);
    };
    zeroes(20);       // title
    zeroes(31 * 30);  // samples, all empty
    file->write<uint8_t>(orders.size());
    file->write<uint8_t>(0);
    const unsigned padding = 128 - orders.size();
    for (auto o : orders) file->write<uint8_t>(o);
    zeroes(padding);
    file->write(tag.data(), tag.size());
    auto cell = [&](unsigned pattern, unsigned row, unsigned channel) {
        file->write<uint8_t>(0);
        file->write<uint8_t>(0);
        file->write<uint8_t>(((channel / 4 + 1) << 4) | (8 + pattern));  // sample 1 or 2, effect 8 or 9
        file->write<uint8_t>(row * 4 + channel % 4);
    };
    const unsigned width = split ? c_channels / 2 : c_channels;
    for (unsigned p = 0; p < c_patterns; p++) {
        for (unsigned first = 0; first < c_channels; first += width) {
            for (unsigned r = 0; r < c_rows; r++) {
                for (unsigned c = first; c < first + width; c++) cell(p, r, c);
            }
        }
    }
    return file;
}

bool convert(PCSX::IO<PCSX::File> mod, std::string& song) {
    PCSX::IO<PCSX::File> out(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    PCSX::IO<PCSX::File> samples(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    if (!PCSX::XMConvert::convert(mod, "test", out, samples)) return false;
    out->rSeek(0);
    song = out->readString(out->size());
    return true;
}

// A song of one channel and two patterns of one row, each given as its note and instrument. The sample is made for
// 33452 Hz, two octaves up.
PCSX::IO<PCSX::File> makeXM(std::vector<std::pair<uint8_t, uint8_t>> rows, unsigned restart) {
    PCSX::IO<PCSX::File> file(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    auto zeroes = [&](unsigned count) {
        while (count--) file->write<uint8_t>(0);
    };
    file->write("Extended Module: ", 17);
    zeroes(20);
    file->write<uint8_t>(0x1a);
    zeroes(20);
    file->write<uint16_t>(0x0104);
    file->write<uint32_t>(20 + 256);
    for (unsigned v : {unsigned(rows.size()), restart, 1u, unsigned(rows.size()), 1u, 1u, 6u, 125u}) {
        file->write<uint16_t>(v);
    }
    for (unsigned i = 0; i < 256; i++) file->write<uint8_t>(i < rows.size() ? i : 0);
    for (auto [note, instrument] : rows) {
        file->write<uint32_t>(9);
        file->write<uint8_t>(0);
        file->write<uint16_t>(1);
        file->write<uint16_t>(3);
        file->write<uint8_t>(0x83);
        file->write<uint8_t>(note);
        file->write<uint8_t>(instrument);
    }
    file->write<uint32_t>(263);
    zeroes(23);
    file->write<uint16_t>(1);
    file->write<uint32_t>(40);
    zeroes(263 - 33);
    constexpr unsigned length = 2800;
    file->write<uint32_t>(length);
    zeroes(8);
    file->write<uint8_t>(64);
    file->write<int8_t>(0);
    file->write<uint8_t>(0);
    file->write<uint8_t>(128);
    file->write<int8_t>(24);
    zeroes(23);
    for (unsigned i = 0; i < length; i++) file->write<int8_t>(i & 32 ? 4 : -4);
    return file;
}

// By how many octaves the rate of the only sample went down.
int rateShift(std::vector<std::pair<uint8_t, uint8_t>> rows, unsigned restart = 0) {
    std::string song;
    if (!convert(makeXM(std::move(rows), restart), song)) return -1;
    auto byte = [&](size_t at) -> unsigned { return uint8_t(song.at(at)); };
    const size_t samples = byte(40) | (byte(41) << 8) | (byte(42) << 16);
    return byte(samples + 23);
}

}  // namespace

TEST(XMConvert, HighNotesOfTheInstrumentBefore) {
    constexpr uint8_t middle = 49, high = middle + 36;
    EXPECT_EQ(rateShift({{middle, 1}, {middle, 1}}), 0);
    EXPECT_EQ(rateShift({{middle, 1}, {high, 1}}), 1);
    // The note has no instrument of its own, and plays the one of the pattern before.
    EXPECT_EQ(rateShift({{middle, 1}, {high, 0}}), 1);
    // The same, once the song starts over.
    EXPECT_EQ(rateShift({{high, 0}, {middle, 1}}), 1);
    // And where it starts over after that note, nothing plays it.
    EXPECT_EQ(rateShift({{high, 0}, {middle, 1}}, 1), 0);
}

TEST(XMConvert, FLT8StoresPatternsInHalves) {
    std::string plain, startrekker;
    ASSERT_TRUE(convert(makeMod("8CHN", false, {1, 0}), plain));
    ASSERT_TRUE(convert(makeMod("FLT8", true, {2, 0}), startrekker));
    EXPECT_GT(plain.size(), c_patterns * c_rows * c_channels);
    EXPECT_TRUE(plain == startrekker);
}

TEST(XMConvert, FLT8RefusesOddOrders) {
    std::string song;
    EXPECT_FALSE(convert(makeMod("FLT8", true, {0, 1}), song));
}
