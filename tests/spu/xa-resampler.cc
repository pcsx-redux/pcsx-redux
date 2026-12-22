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

// XA sectors from the decoder to 44.1 kHz, against what consoles gave for the same sectors: sent
// through the sound map, and read back from the SPU's CD capture ring. Every
// sample captured while a sector played matched, and these are 64 of each. The console is a
// SCPH-5501, or a SCPH-7001 for the two at another volume.

#include "spu/xa-resampler.h"

#include <stdint.h>

#include <array>
#include <vector>

#include "gtest/gtest.h"
#include "supportpsx/adpcm.h"

namespace {

enum class Headers { AllZero = 0, EveryShift = 1, FiltersAndLoud = 3 };

uint8_t header(Headers headers, unsigned unit) {
    switch (headers) {
        case Headers::AllZero:
            return 0;
        case Headers::EveryShift:
            return unit % 13;
        case Headers::FiltersAndLoud:
            return ((unit % 3 + 1) << 4) | (1 + (unit >> 3) % 3);
    }
    return 0;
}

// The probe's mono 4 bit sector: 18 groups of xorshift noise, the first and the last silent.
std::vector<int16_t> decodeSector(Headers headers) {
    using Decoder = PCSX::ADPCM::Decoder;
    std::vector<int16_t> samples;
    std::array<int32_t, 2> history = {};
    uint32_t rng = 0x13579bdf + uint32_t(headers) * 0x1000193;
    for (unsigned group = 0; group < 18; group++) {
        const bool silent = group == 0 || group == 17;
        std::array<uint8_t, 112> data = {};
        for (auto& byte : data) {
            if (silent) break;
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            byte = rng >> 11;
        }
        for (unsigned unit = 0; unit < 8; unit++) {
            int16_t out[28];
            auto expand = [&](unsigned i) -> int32_t {
                return int16_t(((data[i * 4 + unit / 2] >> ((unit & 1) * 4)) & 0x0f) << 12);
            };
            Decoder::decodeXASamples(silent ? 0 : header(headers, group * 8 + unit), expand, history, out, 1);
            samples.insert(samples.end(), std::begin(out), std::end(out));
        }
    }
    return samples;
}

// `lead` silent samples first put the 7:6 pattern where it was when the console took the sector.
void check(Headers headers, bool halfRate, bool emphasis, uint8_t volume, unsigned lead, size_t first,
           const std::vector<int16_t>& expected, uint8_t cross = 0) {
    PCSX::SPU::XAResampler resampler;
    const uint8_t atv[4] = {volume, cross, volume, cross};
    std::vector<int16_t> left, right;
    auto keep = [&](int16_t l, int16_t r) {
        left.push_back(l);
        right.push_back(r);
    };
    for (unsigned i = 0; i < lead; i++) resampler.push(0, 0, halfRate, emphasis, atv, keep);
    for (int16_t sample : decodeSector(headers)) resampler.push(sample, sample, halfRate, emphasis, atv, keep);
    ASSERT_GE(left.size(), first + expected.size());
    EXPECT_EQ(std::vector<int16_t>(left.begin() + first, left.begin() + first + expected.size()), expected);
    EXPECT_EQ(left, right);
}

}  // namespace

TEST(XAResampler, AFilteredStreamClipsInside) {
    check(Headers::FiltersAndLoud, false, false, 0x80, 1, 840,
          {-30040, -29236, -30655, -25811, -23502, -23169, -17301, -15561, -15108, -24619, -30690, -27129, -21377,
           -17310, -18474, -20751, -16983, -8993,  1702,   14405,  24797,  29556,  29747,  29249,  30358,  27004,
           19021,  12418,  3501,   -9996,  -26879, -27412, -11444, 12836,  29940,  28248,  26339,  12698,  -5527,
           -16554, -24222, -30255, -29587, -19927, -11557, -14659, -15074, 2712,   22250,  29626,  29704,  18586,
           -14459, -30876, -29097, -28921, -16127, -12982, -19734, -13650, -14829, -18619, -15865, -24996});
}

TEST(XAResampler, A18900HzStreamUsesEverySeventhOfASample) {
    check(Headers::EveryShift, true, false, 0x80, 1, 880,
          {-8517,  -15941, -28833, -32021, -30629, -10715, 16219, 28669, 23840,  14404,  12783,  19310,  25139,
           20342,  657,    -23584, -31527, -14887, 6201,   7557,  -8366, -17666, -7220,  12405,  24869,  24138,
           14320,  3700,   440,    7156,   18178,  23696,  16589, -1170, -18332, -22014, -10503, 4192,   9474,
           3074,   -7764,  -14457, -12580, -2751,  10662,  20034, 18836, 5489,   -11869, -21381, -20351, -17261,
           -17742, -15527, -2112,  17658,  29365,  26946,  17562, 9676,  4255,   -1175,  -6204,  -7763});
}

TEST(XAResampler, TheEmphasisBit) {
    check(Headers::EveryShift, false, true, 0x80, 5, 440,
          {30,    -140,  193,   -499,  914,   -3211, -15328, -17706, -12765, -17278, -24469, -10551, 5946,
           6623,  13666, 11753, -7729, -3384, -1527, -7844,  6010,   10749,  5439,   9172,   14696,  2033,
           -5638, 2074,  -696,  -6942, -1173, 8639,  1626,   -8603,  -11346, -10010, 6239,   11949,  8364,
           2841,  -896,  2813,  6929,  2478,  -6154, -924,   5228,   3965,   5212,   5020,   2233,   4847,
           -1253, -5214, -4175, -4449, -81,   -2877, 1297,   -98,    2302,   7311,   6083,   9072});
}

TEST(XAResampler, TheMatrixClampsBeforeTheLastFilter) {
    check(Headers::AllZero, false, false, 0xff, 1, 380,
          {32075,  -3867,  -32768, -20176, -32768, -22356, 32767,  -23400, -23217, -11799, -32768, -27659, -32768,
           29463,  -10808, 15371,  13767,  -21560, 15746,  -31331, -26688, 21792,  30982,  31915,  16608,  -4564,
           32767,  22459,  11976,  27607,  32389,  31935,  29851,  16939,  25661,  32767,  15989,  27860,  15470,
           -32768, -26280, -29719, -8879,  32767,  -4151,  -18051, 32767,  -22370, -25457, 32767,  4525,   -32768,
           -31354, -31632, -27581, 32767,  -18724, -15760, -10641, -29241, 32767,  -4549,  -2640,  -32633});
}

TEST(XAResampler, AStepClampsBeforeTheMatrix) {
    check(Headers::AllZero, false, false, 0x40, 1, 580,
          {-9156,  13841, -801,   1659,   2418,   1513,   12548,  12064,  5428,   -6435, -16143, 1593,  6787,
           -13365, -8326, 3968,   -9660,  -9725,  -6456,  -12498, -15219, -14350, -5190, -405,   -6033, -16627,
           1284,   8005,  -15777, -11587, -5706,  -1841,  -14468, -5813,  12778,  8151,  13083,  11775, -7263,
           -9381,  1085,  3789,   -1949,  -14036, -12919, 4447,   -11785, -4511,  11233, -11234, -5563, -12862,
           -274,   -1386, -6935,  -8957,  -12942, -21,    -11731, 8068,   6461,   7786,  9761,   -9676});
}

TEST(XAResampler, AboveDoubleVolumeTheMatrixWraps) {
    check(Headers::AllZero, false, false, 0xff, 1, 700,
          {-699,   16810,  11089,  25417,  -32768, 5496,   4797,   -13650, 20327,  -22945, -3606, 8331,  23970,
           4665,   -27408, 12925,  10861,  -15780, 10445,  32767,  -5832,  11334,  7106,   9635,  10861, 13635,
           11328,  637,    -9235,  -15661, 14894,  -2106,  -14821, 32767,  8372,   14211,  -3181, -6936, 9071,
           -938,   -17325, -14798, 15367,  17598,  32767,  24791,  11860,  -32768, 10997,  32767, 7778,  -29371,
           -32164, -1104,  6448,   719,    -2012,  -21274, 8380,   -3102,  -32768, -4843,  18553, -8646},
          0xff);
}
