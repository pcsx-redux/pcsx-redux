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

// CD-DA from a SCPH-9002: the scrambled bytes of a data sector, which a drive plays as it goes into an audio
// track, read back from the SPU's CD capture ring.
TEST(XAResampler, CDDAIsWhatAConsolePlays) {
    static const int16_t left[] = {
        10507,  -18222, -19015, -31179, -26130, -4123, 17671,  -19183, -6635,  2020,   29063,  -17543, -31383, 18700,
        1747,   -28199, 3435,   13196,  8155,   30219, -21790, -4074,  21252,  -7695,  30307,  -13570, 15888,  -13211,
        20447,  -26870, -25422, 16103,  11351,  27088, -8983,  23284,  -23790, -19723, -26734, -17251, -2834,  -3467,
        -31814, -10027, 3000,   -23979, 4784,   17799, -19143, -31203, -1562,  4583,   9575,   11023,  18547,  1691,
        29135,  23407,  -11411, -22035, -20251, 22327, -3906,  13092,  32763,  -6143,  13440,  3688,   25468,  20200};
    static const int16_t right[] = {
        24263,  -19875, -2126,  8855,   27276,  3083,   -19518, 30668,  2703,   16907,  -23390, -3230,  -7186, -2363,
        -15651, -4966,  17903,  -10971, 18459,  26247,  -16439, -15346, 32067,  18564,  -6487,  22464,  4236,  5419,
        13336,  11847,  -22155, -28470, -25282, 11932,  -9906,  31687,  -18099, 13767,  -20947, -20119, 18252, 1447,
        8499,   6751,   -30926, 14783,  3572,   -19550, -2094,  -23927, -15734, -29558, -25622, 8004,   -2523, 17131,
        9364,   15212,  -25235, -16755, 13387,  -16810, 17520,  21851,  24579,  19968,  5984,   -31570, -5791, -19250};
    static const struct {
        uint8_t volume, cross;
        std::vector<int16_t> expected;
    } arms[] = {
        {0x80, 0x00, {3197,   12195,  6718,   28369,  -21051, -1668, 16970,  -4362, 24682, -9372,
                      11610,  -9261,  15969,  -19696, -20236, 13420, 11443,  22593, -6041, 18484,
                      -19197, -20395, -21867, -17807, -978,   -4550, -28170, -9912, 2656,  -21794,
                      3882,   16601,  -18145, -27422, -2116,  5136,  7852,   10575, 16354}},
        {0xff, 0xff, {23633, 14465,  193,   -11404, 25806,  4945,   -22906, 21196, 30684,  24858,
                      24190, 466,    12234, 5641,   17673,  -32768, -8943,  9322,  -9926,  -13995,
                      23717, -23924, 13003, 9200,   22235,  -2789,  -32768, -9824, -32768, -13185,
                      14775, -7790,  -4883, 31144,  -27833, -28450, -25392, 32767, 24638}},
        {0xff, 0x80, {21094, 16223,  16317,  -11223, 7060,   6885,   -7744,  17702,  29649,  7342,
                      22058, -7181,  25128,  8152,   20266,  -17142, 10569,  25764,  -3963,  5125,
                      -2125, -28121, -6524,  -2571,  3971,   -2521,  -32768, -12086, -21503, -28890,
                      12138, 11005,  -17401, 5066,   -23986, -10723, -12046, 32767,  22912}},
        {0x80, 0x60, {15384,  5201,   16465,  32767,  -25780, -9995,  32767,  8190,  20667,  5202,
                      15504,  -6918,  26558,  -12430, -28487, -9357,  -2356,  27256, -9252,  32767,
                      -25841, -14765, -26060, -26846, 11330,  -4031,  -21990, -5755, -18181, -12110,
                      6406,   2852,   -18129, -32768, -12895, -14485, -9235,  15874, 14348}},
    };
    for (const auto& arm : arms) {
        PCSX::SPU::XAResampler resampler;
        const uint8_t atv[4] = {arm.volume, arm.cross, arm.volume, arm.cross};
        std::vector<int16_t> played;
        for (unsigned i = 0; i < std::size(left); i++) {
            resampler.pushCDDA(left[i], right[i], atv, [&](int16_t l, int16_t) {
                // The first outputs still want samples from before these.
                if (i >= 31) played.push_back(l);
            });
        }
        EXPECT_EQ(played, arm.expected) << unsigned(arm.volume) << " " << unsigned(arm.cross);
    }
}

// The same from another run, with four volumes that differ. In that run the outputs fell on another of the
// three steps. Dropping any other number of bits in the matrix than two misses here.
TEST(XAResampler, CDDAThroughAFullMatrix) {
    static const int16_t left[] = {
        17671,  -19183, -6635,  2020,   29063,  -17543, -31383, 18700,  1747,   -28199, 3435,   13196,  8155,   30219,
        -21790, -4074,  21252,  -7695,  30307,  -13570, 15888,  -13211, 20447,  -26870, -25422, 16103,  11351,  27088,
        -8983,  23284,  -23790, -19723, -26734, -17251, -2834,  -3467,  -31814, -10027, 3000,   -23979, 4784,   17799,
        -19143, -31203, -1562,  4583,   9575,   11023,  18547,  1691,   29135,  23407,  -11411, -22035, -20251, 22327,
        -3906,  13092,  32763,  -6143,  13440,  3688,   25468,  20200,  30548,  10912,  -30718, 31360,  6408,   -6190};
    static const int16_t right[] = {
        -19518, 30668,  2703,   16907,  -23390, -3230,  -7186, -2363,  -15651, -4966, 17903,  -10971, 18459,  26247,
        -16439, -15346, 32067,  18564,  -6487,  22464,  4236,  5419,   13336,  11847, -22155, -28470, -25282, 11932,
        -9906,  31687,  -18099, 13767,  -20947, -20119, 18252, 1447,   8499,   6751,  -30926, 14783,  3572,   -19550,
        -2094,  -23927, -15734, -29558, -25622, 8004,   -2523, 17131,  9364,   15212, -25235, -16755, 13387,  -16810,
        17520,  21851,  24579,  19968,  5984,   -31570, -5791, -19250, 26239,  8184,  -23039, 9184,   -30010, -30179};
    static const struct {
        uint8_t atv[4];
        std::vector<int16_t> left, right;
    } arms[] = {
        {{0x7f, 0x35, 0x63, 0x2b},
         {1938,   20505,  3332,   8759,   -1323, 8366,  6427,   -32768, 3191,  -3370,  28264,  -4438, 19013,
          -2643,  -27521, -15995, -32563, -464,  1860,  -20539, -16979, -1492, -18141, -3082,  12525, -6344,
          -32768, -15565, -2153,  -3256,  9036,  16592, 8382,   18013,  32767, -5499,  -25173, -20450},
         {18821,  4861,   9921,   11271,  -16,  10063, 12107, -22664, -14018, -20374, 15647,  -6343, 20499,
          -923,   -13904, -5200,  -32768, 7753, 5262,  -7760, 2028,   -15243, -9958,  9282,   -7062, -4608,
          -24883, -18579, -12357, -21505, 5348, 6360,  9585,  15039,  22644,  -6681,  -28703, -346}},
        {{0x33, 0x47, 0x5d, 0x6b},
         {20713,  4148,   10778,  11955,  60,   10637, 13013, -22794, -15709, -22354, 15616,  -6755, 21541,
          -842,   -13757, -4627,  -32768, 8479, 5797,  -7405, 3315,   -16812, -9910,  10443,  -8564, -4735,
          -25372, -19608, -13555, -23609, 5375, 6036,  10109, 15540,  22946,  -7048,  -30258, 851},
         {16369,  8343,   9110,   11379,  -278, 10260, 11620,  -27035, -11254, -18042, 19096,  -6322, 21334,
          -1339,  -17545, -7476,  -32768, 6352, 4951,  -10847, -1696,  -13288, -12179, 7280,   -3491, -5158,
          -28513, -19047, -10937, -18966, 6393, 8802,  9849,   16538,  26434,  -6856,  -29527, -4478}},
        {{0x61, 0x3b, 0x17, 0x59},
         {13878,  13112,  8467,   11964,  -633, 10913, 11450,  -32768, -8164,  -15742, 24267,  -6486, 23017,
          -2026,  -22930, -10578, -32768, 4688, 4821,  -15328, -6496,  -11379, -15414, 4850,   1176,  -6420,
          -32268, -19896, -9701,  -16392, 7957, 12310, 10569,  19127,  31975,  -7341,  -31635, -10066},
         {1502,   9419,   1854,  4341,   -579, 4114, 3355,  -17910, 931,   -2300, 13295,  -2260, 9345,
          -1312,  -12921, -7578, -16769, 246,  930,  -9438, -7607,  -1189, -8573, -973,   5277,  -2897,
          -17090, -7826,  -1395, -2277,  4255, 7700, 4085,  8799,   16614, -2822, -12327, -9198}},
    };
    for (const auto& arm : arms) {
        PCSX::SPU::XAResampler resampler;
        resampler.state.stepsTaken = 1;
        std::vector<int16_t> playedLeft, playedRight;
        for (unsigned i = 0; i < std::size(left); i++) {
            resampler.pushCDDA(left[i], right[i], arm.atv, [&](int16_t l, int16_t r) {
                if (i < 32) return;
                playedLeft.push_back(l);
                playedRight.push_back(r);
            });
        }
        EXPECT_EQ(playedLeft, arm.left) << unsigned(arm.atv[0]);
        EXPECT_EQ(playedRight, arm.right) << unsigned(arm.atv[0]);
    }
}
