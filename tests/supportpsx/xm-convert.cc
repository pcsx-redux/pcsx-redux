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

}  // namespace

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
