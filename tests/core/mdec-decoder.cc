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

// The shared MDEC decoder against the emulator it was lifted out of.
//
// The hashes are of what the emulator's decoder gives for each case: the six blocks, the pixels at 24 bits,
// and at 15 bits with STP set. The arithmetic behind them is held against consoles by
// randomBlocksDecodeAsOnTheConsole below. A mismatch here is a change in emulated output, not a test to regenerate.

#include "core/mdec-decoder.h"

#include <stdint.h>
#include <string.h>

#include <cstdlib>
#include <iterator>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "supportpsx/dct.h"
#include "tests/core/mdec-decoder-cases.h"

namespace {

struct Golden {
    const char *name;
    unsigned consumed;  // halfwords one macroblock reads
    uint64_t blocks;    // the six decoded blocks, as little-endian int32
    uint64_t rgb24;     // 768 bytes
    uint64_t rgb15;     // 512 bytes, STP set, little-endian
};

const Golden c_goldens[] = {
    {"DCONLY", 12, 0xd55b373fe428e225ull, 0x6375125760d49f25ull, 0x1cecf7f289a96aa5ull},
    {"DCEDGE", 12, 0xfab3bd577bcfef25ull, 0xd608ac9f535e4ba5ull, 0x6875bb1804116525ull},
    {"FULLAC8", 390, 0xeb89f1006d8b383bull, 0x1a39f481ed371b7dull, 0x7eccf96257beabf2ull},
    {"FULLAC1", 390, 0x964db30ed9daa270ull, 0x811642fd8105c392ull, 0x1aeaebcee9dd0c63ull},
    {"FULLAC63", 390, 0xff985ecd6f26e01eull, 0xddded0c9ee59f140ull, 0xef17aad6c12eeaa6ull},
    {"Q0", 18, 0x56d31687c776783cull, 0x7ff37d979efc722eull, 0xea3ad848453cb03dull},
    {"Q0FULL", 390, 0x33c89a2996cbce73ull, 0x3b905f212239acfdull, 0x109b383be9faa685ull},
    {"SATDC", 12, 0xfab3bd577bcfef25ull, 0xd608ac9f535e4ba5ull, 0x6875bb1804116525ull},
    {"SATAC", 23, 0x343ce13d29f5b83eull, 0xebd1e2ff2ed1b89dull, 0xf1f0498041624f6aull},
    {"NEGSC", 390, 0xe6f0b829e03176d3ull, 0xfb6547942074e2adull, 0x6fa10f9c1faa91a2ull},
    {"HALFSC", 390, 0x567b994f03d8dd1cull, 0xdae6fce6b178ff43ull, 0x805c4290ca397102ull},
    {"RANDSC", 83, 0xa10f1fd8c3afba09ull, 0xd0245bcac9b26b61ull, 0xdc7da9faae2a0e62ull},
    {"NOSCALE", 86, 0x6ab05ef9aa8b9b25ull, 0xdb3681d9568edf25ull, 0x9477a10802415325ull},
    {"YUVRP64", 12, 0x3a6a7b21da32dd25ull, 0x1cb3f37a2c983d65ull, 0xb9e1f7d29dc558a5ull},
    {"YUVRN64", 12, 0xa529da96eaae1f25ull, 0x719fd6f92f747f25ull, 0x4b29ec7e802406a5ull},
    {"YUVRP37", 12, 0xd726f4a2b1880325ull, 0xc60789c0e03aeb25ull, 0xbe4103ba041dc325ull},
    {"YUVRN37", 12, 0x728cd58d24034325ull, 0xa71e6e412ff7e525ull, 0xba3913e408573725ull},
    {"YUVRP101", 12, 0xc87e1fa4f1880325ull, 0x5f6d6eb058b68265ull, 0x02d65a0af0e44025ull},
    {"YUVRN101", 12, 0xcdae6c78e3614325ull, 0x3c4b4a74d8cfb665ull, 0x6c5b358f75df6a25ull},
    {"YUVRP50", 12, 0x06b597668efb2525ull, 0xae17dc95be2bf565ull, 0x40836429f1b67ea5ull},
    {"YUVRN50", 12, 0xbcc826d07efcb225ull, 0x65b610be55b48825ull, 0x4a42ccefaba015a5ull},
    {"YUVRP63", 12, 0xba8cf3554ed7b725ull, 0xddbcd4e8f364cce5ull, 0xb9e1f7d29dc558a5ull},
    {"YUVBP64", 12, 0xecff44dd5a32dd25ull, 0x9eaf12c5146cb3a5ull, 0xc0472d3d9f876625ull},
    {"YUVBN64", 12, 0x532e4a27eba61f25ull, 0x8a27fc67ee4163e5ull, 0xbdec7dccdef29925ull},
    {"YUVBP37", 12, 0x8420094cc6f00325ull, 0xc751a40695bd1165ull, 0xc09ef9673edcae25ull},
    {"YUVBN37", 12, 0xb4785cd00c6b4325ull, 0xc9eccf6efe8a8425ull, 0x8f0c4e5b03946325ull},
    {"YUVBP101", 12, 0xe10eeb4f06f00325ull, 0x5f54a069609f7525ull, 0x06dd771efb099225ull},
    {"YUVBN101", 12, 0x9f8859b053c94325ull, 0x6befc6065e2e4165ull, 0xbcc6d1e5352a5825ull},
    {"YUVBP50", 12, 0x11c133af65db2525ull, 0xcb6ceb4da2583ba5ull, 0x7890df2a5260b825ull},
    {"YUVBN50", 12, 0x22fd4ef23aa8b225ull, 0xd03a9cbf61dcf1e5ull, 0x0a868cb120ac9d25ull},
    {"YUVBP63", 12, 0x70f156e8516fb725ull, 0x55a09cdb63ea0da5ull, 0xc0472d3d9f876625ull},
    {"YUVBOTH", 12, 0x4229ce65bc50b725ull, 0x6682ee19d4e8a765ull, 0x57692c0a557dc225ull},
    {"TIES", 12, 0x1d8dfffd3e866d25ull, 0xe421c01141218665ull, 0x038148d77bdbe925ull},
    {"WRAP", 17, 0x2a68f2bea34fc1a6ull, 0x05060b774c19a268ull, 0xb921679f33ff4293ull},
    {"RAND10", 85, 0x549d96e97ecddd5aull, 0xb64066c7970b41a6ull, 0xde65ea0f55cd3381ull},
    {"RAND11", 78, 0xf402bdfe87e35980ull, 0x1c3951b93d8366e4ull, 0xcbbecd9e4ad9df6cull},
    {"RAND12", 78, 0xaec2f3118bbfd044ull, 0x8f44b40de8dfbb9dull, 0x94a70282b21d3cdcull},
    {"RAND13", 87, 0x6dceaa7f22fdb69cull, 0x441a741211ea1ef9ull, 0x27a2e58223fa0b52ull},
    {"RANDG20", 76, 0xdac6f40240583e82ull, 0x9cf9c2a00118cb2cull, 0x31a323d960e4bb81ull},
    {"RANDG21", 77, 0x8a60ead065e06496ull, 0x0e7a0ed81ed266beull, 0xf2b4e3fb5686e3c4ull},
    {"RANDG22", 73, 0x4f7c3446e81a1261ull, 0xdee5fbd61080daf8ull, 0xdbebe03cd504644eull},
    {"RANDG23", 94, 0x32b688655a0e991cull, 0xe5cd1deb1f99aec4ull, 0xcf6a2a200c93b4d6ull},
};

uint64_t fnv1a(const uint8_t *p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

uint64_t hashBlocks(const int *blk) {
    std::vector<uint8_t> b;
    for (unsigned i = 0; i < PCSX::MDECDecoder::BLOCKS * PCSX::MDECDecoder::DSIZE2; i++) {
        const uint32_t v = static_cast<uint32_t>(blk[i]);
        for (int s = 0; s < 32; s += 8) b.push_back(static_cast<uint8_t>(v >> s));
    }
    return fnv1a(b.data(), b.size());
}

// The chip state the rig leaves behind: MDEC(2), then MDEC(3) only if the case
// uploads one, which leaves the power-on all-zero matrix otherwise.
PCSX::MDECDecoder::Tables tablesFor(const MDECDecoderCases::Case &c) {
    PCSX::MDECDecoder::Tables t;
    t.setQuant(c.quant, c.quant + 64);
    if (c.uploadScale) t.setScale(c.scale);
    return t;
}

const Golden *goldenFor(const std::string &name) {
    for (auto &g : c_goldens) {
        if (name == g.name) return &g;
    }
    return nullptr;
}

}  // namespace

TEST(MDECDecoder, everyCaseDecodesToTheEmulatorsCapture) {
    const auto cases = MDECDecoderCases::all();
    ASSERT_EQ(cases.size(), std::size(c_goldens));
    for (auto &c : cases) {
        SCOPED_TRACE(c.name);
        const Golden *g = goldenFor(c.name);
        ASSERT_NE(g, nullptr);
        const auto t = tablesFor(c);
        int blk[PCSX::MDECDecoder::BLOCKS * PCSX::MDECDecoder::DSIZE2];
        PCSX::MDECDecoder::Status status;
        const uint16_t *end =
            PCSX::MDECDecoder::decodeMacroblock(blk, c.rl.data(), t, c.rl.data() + c.rl.size(), &status);
        EXPECT_EQ(status.anomaly, PCSX::MDECDecoder::Anomaly::None);
        EXPECT_EQ(static_cast<unsigned>(end - c.rl.data()), g->consumed);
        EXPECT_EQ(hashBlocks(blk), g->blocks);

        uint8_t rgb24[16 * 16 * 3];
        PCSX::MDECDecoder::toRGB24(blk, rgb24);
        EXPECT_EQ(fnv1a(rgb24, sizeof(rgb24)), g->rgb24);

        uint16_t rgb15[16 * 16];
        PCSX::MDECDecoder::toRGB15(blk, rgb15, false, true);
        EXPECT_EQ(fnv1a(reinterpret_cast<const uint8_t *>(rgb15), sizeof(rgb15)), g->rgb15);
    }
}

// Random blocks as consoles decode them. The generator is that of the program that ran there, and the hashes are
// of the words SCPH-1000 and 5501 gave, in order. The random scale tables are what shows the width of every step.
TEST(MDECDecoder, randomBlocksDecodeAsOnTheConsole) {
    using namespace PCSX::MDECDecoder;
    static const uint8_t c_codes[8] = {1, 2, 3, 5, 9, 17, 40, 63};
    static const uint16_t c_amplitudes[8] = {500, 350, 280, 220, 160, 110, 70, 50};
    struct Set {
        int quant;    // Quant values go from 1 to this.
        int scale;    // And so does the scale, 0 being always 0 and 8 always 8.
        int dc;       // Up to this on either side.
        bool random;  // The scale table.
        bool colour;  // 24bpp instead of 8bpp.
        unsigned runs;
        unsigned blocks;
        uint64_t hash;
        int (*amplitude)(unsigned c);
    };
    static const Set c_sets[] = {
        {1, 8, 400, false, false, 12, 16, 0x1cde5a6ceaf3d109ull, [](unsigned c) { return int(c_amplitudes[c]); }},
        {40, 12, 12, false, false, 12, 16, 0x3b12c1dea0210904ull, [](unsigned c) { return 1 + c_amplitudes[c] / 14; }},
        {1, 8, 250, false, true, 8, 18, 0xccba7403466456f8ull, [](unsigned c) { return c_amplitudes[c] / 3 + 1; }},
        {30, 0, 300, false, false, 6, 16, 0x7f59aab380dc23a1ull, [](unsigned) { return 300; }},
        {255, 63, 511, false, false, 6, 16, 0xe7616009b993429aull, [](unsigned) { return 511; }},
        {30, 12, 20, true, false, 6, 16, 0x7973509f8c0a9160ull, [](unsigned c) { return 1 + 300 / c_codes[c]; }},
        {255, 63, 511, true, false, 6, 16, 0x87368bbb7ed0ca6full, [](unsigned) { return 511; }},
    };
    uint32_t seed = 12345;
    auto random = [&seed](int n) {
        seed = seed * 1103515245 + 12345;
        return int((seed >> 16) % uint32_t(n));
    };
    auto code = [](int run, int level) { return uint16_t((run << 10) | (level & 0x3ff)); };
    for (unsigned i = 0; i < std::size(c_sets); i++) {
        SCOPED_TRACE(i);
        const Set &set = c_sets[i];
        // The console ran the first three sets as one program and the others as another.
        if (i == 3) seed = 12345;
        const bool fixedScale = set.scale == 0 || set.scale == 8;
        uint8_t quant[128];
        for (auto &q : quant) q = set.quant == 1 ? 1 : 1 + random(set.quant);
        int16_t scale[64];
        for (unsigned j = 0; j < 64; j++) scale[j] = set.random ? int16_t(random(65536)) : standardScaleTable()[j];
        Tables tables;
        tables.setQuant(quant, quant + 64);
        tables.setScale(scale);
        std::vector<uint8_t> bytes;
        for (unsigned b = 0; b < set.runs * set.blocks; b++) {
            static int chroma[2 * DSIZE2];
            const unsigned c = random(8);
            const int q = fixedScale ? set.scale : 1 + random(set.scale);
            const int amplitude = set.amplitude(c);
            std::vector<uint16_t> stream = {code(q, random(2 * set.dc + 1) - set.dc)};
            int k = 0;
            for (unsigned n = 0; n < c_codes[c]; n++) {
                const int run = random(4);
                k += run + 1;
                if (k > 63) break;
                stream.push_back(code(run, random(2 * amplitude + 1) - amplitude));
            }
            stream.push_back(0xfe00);
            const unsigned part = set.colour ? b % 6 : 2;
            int block[DSIZE2];
            decodeBlock(part < 2 ? chroma + part * DSIZE2 : block, stream.data(), tables, part >= 2);
            if (part < 2) continue;
            uint32_t words[48];
            Output format;
            format.depth = set.colour ? Depth::RGB24 : Depth::Mono8;
            toWords(words, block, chroma, part - 2, 0, DSIZE, format);
            for (unsigned w = 0; w < wordsPerRow(format.depth) * DSIZE; w++) {
                for (unsigned s = 0; s < 32; s += 8) bytes.push_back(uint8_t(words[w] >> s));
            }
        }
        EXPECT_EQ(fnv1a(bytes.data(), bytes.size()), set.hash);
    }
}

// tools/mdec rawdecode is decodeFrame. Stitch every case that shares the standard
// tables into one stream and check that each macroblock lands, in both orders,
// with exactly the bytes the emulator produced for it alone.
TEST(MDECDecoder, aFrameIsTheEmulatorsMacroblocksInPlace) {
    const auto cases = MDECDecoderCases::all();
    std::vector<const MDECDecoderCases::Case *> same;
    for (auto &c : cases) {
        if (c.uploadScale && memcmp(c.scale, MDECDecoderCases::c_stdScale, sizeof(c.scale)) == 0 &&
            memcmp(c.quant, MDECDecoderCases::c_stdQuant, 64) == 0 &&
            memcmp(c.quant + 64, MDECDecoderCases::c_stdQuant, 64) == 0) {
            same.push_back(&c);
        }
    }
    ASSERT_GE(same.size(), 8u);
    std::vector<uint16_t> stream;
    for (auto *c : same) stream.insert(stream.end(), c->rl.begin(), c->rl.end());
    const auto t = tablesFor(*same[0]);
    const unsigned n = static_cast<unsigned>(same.size());

    for (bool column : {false, true}) {
        SCOPED_TRACE(column ? "column" : "raster");
        // One row of macroblocks raster, one column of them column-major: either
        // way the stream order is the case order.
        const unsigned w = column ? 16 : 16 * n, h = column ? 16 * n : 16;
        std::vector<uint8_t> image(w * h * 3);
        const auto frame = PCSX::MDECDecoder::decodeFrame(stream.data(), static_cast<unsigned>(stream.size()), t, w, h,
                                                          column, image.data());
        EXPECT_EQ(frame.status.anomaly, PCSX::MDECDecoder::Anomaly::None);
        EXPECT_EQ(frame.consumed, stream.size());
        for (unsigned i = 0; i < n; i++) {
            SCOPED_TRACE(same[i]->name);
            uint8_t mb[16 * 16 * 3];
            for (unsigned py = 0; py < 16; py++) {
                const unsigned x = column ? 0 : i * 16, y = (column ? i * 16 : 0) + py;
                memcpy(mb + py * 48, image.data() + (y * w + x) * 3, 48);
            }
            EXPECT_EQ(fnv1a(mb, sizeof(mb)), goldenFor(same[i]->name)->rgb24);
        }
    }
}

// setStandard() has to leave the tables as usable as uploading the standard ones
// does: the decoder reads the prescaled quant tables, not the raw ones.
TEST(MDECDecoder, setStandardDecodesLikeUploadingTheStandardTables) {
    const auto cases = MDECDecoderCases::all();
    std::vector<uint16_t> stream;
    unsigned n = 0;
    for (auto &c : cases) {
        if (c.uploadScale && memcmp(c.scale, MDECDecoderCases::c_stdScale, sizeof(c.scale)) == 0 &&
            memcmp(c.quant, MDECDecoderCases::c_stdQuant, 64) == 0 &&
            memcmp(c.quant + 64, MDECDecoderCases::c_stdQuant, 64) == 0) {
            stream.insert(stream.end(), c.rl.begin(), c.rl.end());
            n++;
        }
    }
    ASSERT_GE(n, 8u);

    PCSX::MDECDecoder::Tables uploaded;
    uploaded.setQuant(PCSX::DCT::standardQuantTable(), PCSX::DCT::standardQuantTable());
    uploaded.setScale(PCSX::MDECDecoder::standardScaleTable());
    PCSX::MDECDecoder::Tables standard;
    standard.setStandard();

    const unsigned w = 16 * n, h = 16;
    std::vector<uint8_t> want(w * h * 3), got(w * h * 3);
    const auto a = PCSX::MDECDecoder::decodeFrame(stream.data(), static_cast<unsigned>(stream.size()), uploaded, w, h,
                                                  false, want.data());
    const auto b = PCSX::MDECDecoder::decodeFrame(stream.data(), static_cast<unsigned>(stream.size()), standard, w, h,
                                                  false, got.data());
    EXPECT_EQ(a.status.anomaly, PCSX::MDECDecoder::Anomaly::None);
    EXPECT_EQ(b.status.anomaly, PCSX::MDECDecoder::Anomaly::None);
    EXPECT_EQ(b.consumed, a.consumed);
    EXPECT_EQ(memcmp(standard.qtY, uploaded.qtY, sizeof(uploaded.qtY)), 0);
    EXPECT_EQ(memcmp(standard.qtUV, uploaded.qtUV, sizeof(uploaded.qtUV)), 0);
    EXPECT_EQ(memcmp(standard.scale, uploaded.scale, sizeof(uploaded.scale)), 0);
    unsigned differ = 0, maxErr = 0;
    for (size_t i = 0; i < want.size(); i++) {
        const unsigned e = static_cast<unsigned>(std::abs(int(want[i]) - int(got[i])));
        if (e) differ++;
        if (e > maxErr) maxErr = e;
    }
    EXPECT_EQ(differ, 0u) << "of " << want.size() << " bytes, max error " << maxErr;
}

// The emulator reads unbounded and never sees these; a file decode must stop.
TEST(MDECDecoder, aBoundedDecodeReportsWhereTheStreamWentWrong) {
    const auto cases = MDECDecoderCases::all();
    const auto &c = cases[0];
    const auto t = tablesFor(c);
    int blk[PCSX::MDECDecoder::BLOCKS * PCSX::MDECDecoder::DSIZE2];

    // DCONLY is header, FE00h, six times. Cut it before block 3's header, then
    // between block 3's header and its terminator.
    PCSX::MDECDecoder::Status atHeader;
    PCSX::MDECDecoder::decodeMacroblock(blk, c.rl.data(), t, c.rl.data() + 6, &atHeader);
    EXPECT_EQ(atHeader.anomaly, PCSX::MDECDecoder::Anomaly::Exhausted);
    EXPECT_EQ(atHeader.block, 3u);
    EXPECT_TRUE(atHeader.atHeader);

    PCSX::MDECDecoder::Status inside;
    PCSX::MDECDecoder::decodeMacroblock(blk, c.rl.data(), t, c.rl.data() + 7, &inside);
    EXPECT_EQ(inside.anomaly, PCSX::MDECDecoder::Anomaly::Exhausted);
    EXPECT_EQ(inside.block, 3u);
    EXPECT_FALSE(inside.atHeader);

    // A run of 63 from k = 1 goes past coefficient 63. Like the emulator, the
    // block ends there and the walk carries on.
    std::vector<uint16_t> rl = {MDECDecoderCases::header(8, 1), MDECDecoderCases::ac(0, 5),
                                MDECDecoderCases::ac(63, 5)};
    for (int i = 0; i < 5; i++) {
        rl.push_back(MDECDecoderCases::header(8, 1));
        rl.push_back(0xfe00);
    }
    PCSX::MDECDecoder::Status past;
    const uint16_t *end = PCSX::MDECDecoder::decodeMacroblock(blk, rl.data(), t, rl.data() + rl.size(), &past);
    EXPECT_EQ(past.anomaly, PCSX::MDECDecoder::Anomaly::RunPast63);
    EXPECT_EQ(past.block, 0u);
    EXPECT_EQ(end, rl.data() + rl.size());
}
