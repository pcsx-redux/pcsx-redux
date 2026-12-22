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

// Voice ADPCM decoding. The expected samples follow the arithmetic measured on
// silicon: SCPH-1000, SCPH-1001, SCPH-5501 and SCPH-9002 match it bit for bit in
// nugget's tests/spu/adpcm-decode.

#include <stdint.h>

#include <algorithm>
#include <array>
#include <vector>

#include "gtest/gtest.h"
#include "spu/adpcm.h"

namespace {

using PCSX::SPU::AdpcmDecoder;
using Nibbles = std::array<uint8_t, 14>;

constexpr Nibbles kMixed = {0xa5, 0x4d, 0xca, 0x18, 0x25, 0x30, 0xbb, 0x1d, 0x6d, 0x13, 0x2c, 0xde, 0xd6, 0x23};

std::vector<int32_t> decode(AdpcmDecoder &decoder, uint8_t header, const Nibbles &nibbles) {
    uint8_t block[16] = {header, 0};
    std::copy(nibbles.begin(), nibbles.end(), block + 2);
    decoder.decodeBlock(block);
    std::vector<int32_t> samples;
    while (!decoder.bufferExhausted()) samples.push_back(decoder.takeSample());
    return samples;
}

std::vector<int32_t> decode(uint8_t header, const Nibbles &nibbles) {
    AdpcmDecoder decoder;
    return decode(decoder, header, nibbles);
}

Nibbles filled(uint8_t value) {
    Nibbles nibbles;
    nibbles.fill(value);
    return nibbles;
}

}  // namespace

TEST(SPUAdpcmDecode, feedbackTermsKeepAGuardBit) {
    EXPECT_EQ(decode(0x48, kMixed), (std::vector<int32_t>{80,   56,   -17,  -21,  -121, -276, -542, -759, -859, -894,
                                                          -900, -830, -819, -864, -928, -943, -976, -881, -717, -526,
                                                          -395, -228, -97,  -20,  148,  252,  389,  537}));
    EXPECT_EQ(decode(0x27, kMixed),
              (std::vector<int32_t>{160,   95,    -56,   -51,   -239,  -517,  -991,  -1329, -1424, -1416,
                                    -1388, -1248, -1275, -1438, -1645, -1756, -1915, -1823, -1625, -1407,
                                    -1337, -1196, -1128, -1152, -962,  -889,  -720,  -508}));
}

TEST(SPUAdpcmDecode, historyHoldsTheClampedSample) {
    // Clips high, then has to come back: an unclamped history stays pinned at the rail.
    const Nibbles nibbles = {0x77, 0x77, 0x77, 0x77, 0x88, 0x88, 0x88, 0x01, 0xe2, 0x3d, 0x10, 0xf4, 0x25, 0xcb};
    EXPECT_EQ(decode(0x41, nibbles),
              (std::vector<int32_t>{14336,  32767,  32767,  32767,  32767,  32767,  32767,  32767,  15358,  -17828,
                                    -32768, -32768, -32768, -32768, -29696, -25888, -17413, -13020, -14639, -9556,
                                    -4493,  2441,   17057,  28178,  32767,  32767,  21502,  2076}));
}

TEST(SPUAdpcmDecode, filters5To15HaveNoFeedback) {
    const auto unfiltered = decode(0x04, kMixed);
    for (int filter = 5; filter < 16; filter++) {
        AdpcmDecoder decoder;
        decode(decoder, 0x00, filled(0x77));
        EXPECT_EQ(decode(decoder, (filter << 4) | 4, kMixed), unfiltered) << "filter " << filter;
    }
}

TEST(SPUAdpcmDecode, shifts13To15LeaveOnlyTheSign) {
    for (int shift = 13; shift < 16; shift++) {
        EXPECT_EQ(decode(shift, filled(0x7f)), decode(0x0d, filled(0x1e))) << "shift " << shift;
        EXPECT_EQ(decode(shift, filled(0xff)), std::vector<int32_t>(28, -128)) << "shift " << shift;
        EXPECT_EQ(decode(shift, filled(0x77)), std::vector<int32_t>(28, 0)) << "shift " << shift;
    }
}
