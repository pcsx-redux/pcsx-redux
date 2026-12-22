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
#include "supportpsx/adpcm.h"

namespace {

using PCSX::SPU::AdpcmDecoder;
using Nibbles = std::array<uint8_t, 14>;

constexpr Nibbles kMixed = {0xa5, 0x4d, 0xca, 0x18, 0x25, 0x30, 0xbb, 0x1d, 0x6d, 0x13, 0x2c, 0xde, 0xd6, 0x23};

using History = std::array<int32_t, 2>;

std::vector<int32_t> decode(History &history, uint8_t header, const Nibbles &nibbles) {
    uint8_t block[16] = {header, 0};
    std::copy(nibbles.begin(), nibbles.end(), block + 2);
    std::vector<int32_t> samples(28);
    PCSX::ADPCM::Decoder::decodeSPUSamples(block, history, samples.data());
    return samples;
}

std::vector<int32_t> decode(uint8_t header, const Nibbles &nibbles) {
    History history = {};
    return decode(history, header, nibbles);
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
        History history = {};
        decode(history, 0x00, filled(0x77));
        EXPECT_EQ(decode(history, (filter << 4) | 4, kMixed), unfiltered) << "filter " << filter;
    }
}

TEST(SPUAdpcmDecode, shifts13To15LeaveOnlyTheSign) {
    for (int shift = 13; shift < 16; shift++) {
        EXPECT_EQ(decode(shift, filled(0x7f)), decode(0x0d, filled(0x1e))) << "shift " << shift;
        EXPECT_EQ(decode(shift, filled(0xff)), std::vector<int32_t>(28, -128)) << "shift " << shift;
        EXPECT_EQ(decode(shift, filled(0x77)), std::vector<int32_t>(28, 0)) << "shift " << shift;
    }
}

// The history a key-on leaves is the end of a 12 sample group counted from the voice's own
// key-on, wherever the old voice was in its 28 sample blocks. The pairs are from silicon.
TEST(SPUAdpcmDecode, keyOnKeepsTheHistoryOfTheLastDecodedGroup) {
    // Four filter 2 blocks, so that neighbouring samples all differ, then a silent filter 4 one.
    uint8_t ram[16 * 5] = {};
    for (int block = 0; block < 4; block++) {
        ram[block * 16] = 0x24;
        for (int i = 0; i < 14; i++) ram[block * 16 + 2 + i] = kMixed[(i * 3 + block) % 14];
    }
    ram[16 * 4] = 0x4c;
    std::vector<int32_t> old;
    History history = {};
    for (int block = 0; block < 4; block++) {
        old.resize(old.size() + 28);
        PCSX::ADPCM::Decoder::decodeSPUSamples(ram + block * 16, history, &*old.end() - 28);
    }

    struct Case {
        int newest;  // last sample the old voice played
        int group;   // last sample of the group the history comes from
    };
    // In turn: 8 samples ahead, 3 behind, 8 ahead in the next block, 3 behind in the previous one.
    for (const auto &[newest, group] : {Case{3, 11}, Case{14, 11}, Case{15, 23}, Case{26, 23}, Case{27, 35},
                                        Case{38, 35}, Case{75, 83}, Case{86, 83}}) {
        AdpcmDecoder decoder;
        decoder.setStart(ram);
        decoder.setLoop(ram);
        decoder.keyOn();
        decoder.readGroup(ram, false);
        for (int taken = 0; taken <= newest; taken++) {
            EXPECT_EQ(decoder.takeSample(), old[taken]);
            // The SPU looks at most once per output sample, which takes 1 to 4 of these.
            if (decoder.wantsGroup(0)) decoder.readGroup(ram, false);
        }
        decoder.setStart(ram + 16 * 4);
        decoder.keyOn();
        decoder.readGroup(ram, false);
        EXPECT_EQ(decoder.takeSample(), ((old[group] * 122 >> 5) + (old[group - 1] * -60 >> 5)) >> 1)
            << "newest " << newest;
    }
}

// The decoder behind the sample player and Lua rounds like the voices do.
TEST(SPUAdpcmDecode, sharedWithTheBlockDecoder) {
    PCSX::ADPCM::Decoder decoder;
    uint8_t block[16] = {0x48, 0};
    std::copy(kMixed.begin(), kMixed.end(), block + 2);
    int16_t samples[28];
    decoder.decodeSPUBlock(block, samples);
    EXPECT_EQ((std::vector<int32_t>(samples, samples + 8)),
              (std::vector<int32_t>{80, 56, -17, -21, -121, -276, -542, -759}));
    // Filter 9 has no feedback, whatever came before.
    block[0] = 0x9e;
    decoder.decodeSPUBlock(block, samples);
    EXPECT_EQ(samples[0], 0);
    EXPECT_EQ(samples[1], -128);
}

// XA units keep four more bits in the feedback loop, look at two bits of the filter, and leave
// -64 or 0 for shifts 13 to 15.
TEST(XAAdpcmDecode, unitsRoundWithFourMoreBits) {
    using Decoder = PCSX::ADPCM::Decoder;
    auto decodeXA = [](uint8_t header) {
        std::array<int32_t, 2> history = {};
        std::vector<int32_t> samples(28);
        auto expand = [](unsigned i) -> int32_t {
            return static_cast<int16_t>(((kMixed[i / 2] >> ((i & 1) * 4)) & 15) << 12);
        };
        Decoder::decodeXASamples(header, expand, history, samples.data(), 1);
        return samples;
    };
    const std::vector<int32_t> filter2 = {80,   47,   -28,  -24,  -117, -255, -491, -659, -705, -700,
                                          -685, -613, -626, -707, -809, -864, -943, -896, -796, -687,
                                          -651, -580, -545, -556, -461, -424, -340, -234};
    EXPECT_EQ(decodeXA(0x28), filter2);
    EXPECT_EQ(decodeXA(0x68), filter2);
    EXPECT_EQ(decodeXA(0x18),
              (std::vector<int32_t>{80,   -21,  -68,  0,    -96, -154, -273, -240, -145, -104, -97, -43, -121, -193,
                                    -229, -199, -234, -124, -68, -48,  -109, -70,  -98,  -140, -35, -81, -28,  6}));
    EXPECT_EQ(decodeXA(0x0e), (std::vector<int32_t>{0,   -64, -64, 0, -64, -64, -64, 0, 0,   0,   0, 0,   -64, -64,
                                                    -64, 0,   -64, 0, 0,   0,   -64, 0, -64, -64, 0, -64, 0,   0}));
}
