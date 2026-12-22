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

#include "supportpsx/vag.h"

#include <stdint.h>
#include <string.h>

#include <cmath>
#include <numbers>
#include <stdexcept>
#include <vector>

#include "gtest/gtest.h"
#include "support/file.h"
#include "support/wav.h"
#include "supportpsx/adpcm.h"

namespace {

std::vector<int16_t> sine(unsigned count, double frequency, double rate, double amplitude = 12000.0) {
    std::vector<int16_t> ret(count);
    for (unsigned i = 0; i < count; i++) {
        ret[i] = int16_t(std::lround(amplitude * std::sin(2.0 * std::numbers::pi * frequency * i / rate)));
    }
    return ret;
}

uint32_t be32(const uint8_t* p) { return (p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

// Signal to noise ratio of `decoded` against `reference`, over the first `count` samples, in dB.
double snr(const int16_t* reference, const int16_t* decoded, size_t count) {
    double signal = 0.0;
    double noise = 0.0;
    for (size_t i = 0; i < count; i++) {
        signal += double(reference[i]) * reference[i];
        const double d = double(reference[i]) - decoded[i];
        noise += d * d;
    }
    return 10.0 * std::log10(signal / std::max(noise, 1.0));
}

// Decodes ADPCM blocks with Redux's decoder, collecting each block's flags.
std::vector<int16_t> decode(const uint8_t* adpcm, size_t blocks, std::vector<uint8_t>* flags = nullptr) {
    PCSX::ADPCM::Decoder decoder;
    decoder.reset();
    std::vector<int16_t> ret(blocks * 28);
    for (size_t b = 0; b < blocks; b++) {
        uint8_t f;
        decoder.decodeSPUBlock(adpcm + b * 16, ret.data() + b * 28, &f);
        if (flags) flags->push_back(f);
    }
    return ret;
}

}  // namespace

TEST(VAG, OneShotHeaderFlagsAndTrailer) {
    const auto pcm = sine(1000, 440.0, 22050.0);
    PCSX::VAG::Options options;
    options.sampleRate = 22050;
    options.name = "sine";
    const auto result = PCSX::VAG::encode(pcm, options);
    const auto& d = result.data;

    // 1000 samples are 36 blocks of 28, behind a silent block, and before the trailer.
    const size_t blocks = 1 + 36 + 1;
    ASSERT_EQ(d.size(), 48 + blocks * 16);
    EXPECT_EQ(0, memcmp(d.data(), "VAGp", 4));
    EXPECT_EQ(be32(d.data() + 0x04), 3);
    EXPECT_EQ(be32(d.data() + 0x08), 0);
    EXPECT_EQ(be32(d.data() + 0x0c), blocks * 16);
    EXPECT_EQ(be32(d.data() + 0x10), 22050);
    for (unsigned i = 0x14; i < 0x20; i++) EXPECT_EQ(d[i], 0) << i;
    EXPECT_EQ(0, memcmp(d.data() + 0x20, "sine\0\0\0\0\0\0\0\0\0\0\0\0", 16));

    const uint8_t* adpcm = d.data() + 48;
    for (unsigned i = 0; i < 16; i++) EXPECT_EQ(adpcm[i], 0) << i;

    std::vector<uint8_t> flags;
    const auto decoded = decode(adpcm + 16, 36, &flags);
    EXPECT_EQ(flags[0], 0x04);
    for (unsigned b = 1; b < 35; b++) EXPECT_EQ(flags[b], 0x00) << b;
    EXPECT_EQ(flags[35], 0x01);

    const uint8_t trailer[16] = {0x00, 0x07, 0x77, 0x77, 0x77, 0x77, 0x77, 0x77,
                                 0x77, 0x77, 0x77, 0x77, 0x77, 0x77, 0x77, 0x77};
    EXPECT_EQ(0, memcmp(adpcm + 37 * 16, trailer, 16));

    const double ratio = snr(pcm.data(), decoded.data(), pcm.size());
    EXPECT_GT(ratio, 30.0);

    const auto header = PCSX::VAG::parseHeader(d);
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header->version, 3);
    EXPECT_EQ(header->dataSize, blocks * 16);
    EXPECT_EQ(header->sampleRate, 22050);
    EXPECT_EQ(header->name, "sine");
}

TEST(VAG, RawIsTheDataWithoutTheHeader) {
    const auto pcm = sine(300, 1000.0, 44100.0);
    PCSX::VAG::Options options;
    const auto withHeader = PCSX::VAG::encode(pcm, options);
    options.header = false;
    const auto raw = PCSX::VAG::encode(pcm, options);
    ASSERT_EQ(raw.data.size() + 48, withHeader.data.size());
    EXPECT_EQ(0, memcmp(raw.data.data(), withHeader.data.data() + 48, raw.data.size()));
    EXPECT_FALSE(PCSX::VAG::parseHeader(raw.data).has_value());
}

TEST(VAG, AlignedLoopFlags) {
    // A loop of 40 whole blocks, from block 20 to block 60 of the input.
    const auto pcm = sine(2000, 551.25, 44100.0);
    PCSX::VAG::Options options;
    options.loop = PCSX::VAG::Loop{560, 1680};
    const auto result = PCSX::VAG::encode(pcm, options);
    EXPECT_EQ(result.pad, 0);
    EXPECT_EQ(result.unroll, 1);
    EXPECT_TRUE(result.exact);
    // Silent block, then 60 blocks; the rest of the input, after the loop end, is dropped, and a
    // looped sample has no trailer.
    ASSERT_EQ(result.data.size(), 48 + 61 * 16);
    EXPECT_EQ(be32(result.data.data() + 0x0c), 61 * 16);
    EXPECT_EQ(result.loopOffset, 21 * 16);

    const uint8_t* adpcm = result.data.data() + 48;
    EXPECT_EQ(adpcm[1], 0x00);
    std::vector<uint8_t> flags;
    const auto decoded = decode(adpcm + 16, 60, &flags);
    for (unsigned b = 0; b < 20; b++) EXPECT_EQ(flags[b], 0x02) << b;
    EXPECT_EQ(flags[20], 0x06);
    for (unsigned b = 21; b < 59; b++) EXPECT_EQ(flags[b], 0x02) << b;
    EXPECT_EQ(flags[59], 0x03);
    // The loop start block uses filter 0, so it decodes the same coming from the loop end.
    EXPECT_EQ(adpcm[21 * 16] >> 4, 0);

    EXPECT_GT(snr(pcm.data(), decoded.data(), 1680), 30.0);

    // Play the loop end into the loop start, as the SPU does, and check the second pass.
    PCSX::ADPCM::Decoder decoder;
    decoder.reset();
    std::vector<int16_t> walk;
    int16_t out[28];
    for (unsigned b = 1; b <= 60; b++) {
        decoder.decodeSPUBlock(adpcm + b * 16, out);
        walk.insert(walk.end(), out, out + 28);
    }
    for (unsigned b = 21; b <= 60; b++) {
        decoder.decodeSPUBlock(adpcm + b * 16, out);
        walk.insert(walk.end(), out, out + 28);
    }
    EXPECT_GT(snr(pcm.data() + 560, walk.data() + 1680, 1120), 30.0);
}

TEST(VAG, UnalignedLoopIsPaddedAndUnrolled) {
    const auto pcm = sine(400, 882.0, 44100.0);
    PCSX::VAG::Options options;
    options.loop = PCSX::VAG::Loop{100, 150};
    const auto result = PCSX::VAG::encode(pcm, options);
    // 12 zeros in front bring the loop start to sample 112, block 4. A 50 sample loop repeated
    // 14 times is 700 samples, 25 blocks.
    EXPECT_EQ(result.pad, 12);
    EXPECT_EQ(result.unroll, 14);
    EXPECT_TRUE(result.exact);
    ASSERT_EQ(result.data.size(), 48 + (1 + 4 + 25) * 16);
    EXPECT_EQ(result.loopOffset, 5 * 16);
    const uint8_t* adpcm = result.data.data() + 48;
    for (unsigned b = 1; b < 30; b++) {
        uint8_t expected = 0x02;
        if (b == 5) expected |= 0x04;
        if (b == 29) expected |= 0x01;
        EXPECT_EQ(adpcm[b * 16 + 1], expected) << b;
    }

    options.unrollLoop = false;
    const auto rounded = PCSX::VAG::encode(pcm, options);
    EXPECT_EQ(rounded.unroll, 1);
    EXPECT_FALSE(rounded.exact);
    // 50 samples round to 2 blocks.
    EXPECT_EQ(rounded.data.size(), 48 + (1 + 4 + 2) * 16);
}

TEST(VAG, BadArguments) {
    const auto pcm = sine(100, 440.0, 44100.0);
    PCSX::VAG::Options options;
    options.loop = PCSX::VAG::Loop{50, 101};
    EXPECT_THROW(PCSX::VAG::encode(pcm, options), std::invalid_argument);
    options.loop = PCSX::VAG::Loop{50, 50};
    EXPECT_THROW(PCSX::VAG::encode(pcm, options), std::invalid_argument);
    options.loop.reset();
    options.name = "seventeen-chars!!";
    EXPECT_THROW(PCSX::VAG::encode(pcm, options), std::invalid_argument);
}

namespace {

void put16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(x & 0xff);
    v.push_back(x >> 8);
}

void put32(std::vector<uint8_t>& v, uint32_t x) {
    put16(v, x & 0xffff);
    put16(v, x >> 16);
}

void chunk(std::vector<uint8_t>& v, const char* id, const std::vector<uint8_t>& body) {
    v.insert(v.end(), id, id + 4);
    put32(v, body.size());
    v.insert(v.end(), body.begin(), body.end());
    if (body.size() & 1) v.push_back(0);
}

std::vector<uint8_t> fmtChunk(uint16_t format, uint16_t channels, uint32_t rate, uint16_t bits) {
    std::vector<uint8_t> f;
    put16(f, format);
    put16(f, channels);
    put32(f, rate);
    put32(f, rate * channels * bits / 8);
    put16(f, channels * bits / 8);
    put16(f, bits);
    return f;
}

// A smpl chunk with a single forward loop; `last` is the last sample of the loop, as stored.
std::vector<uint8_t> smplChunk(uint32_t start, uint32_t last) {
    std::vector<uint8_t> s;
    for (unsigned i = 0; i < 7; i++) put32(s, 0);
    put32(s, 1);  // one loop
    put32(s, 0);  // no sampler data
    put32(s, 0);  // cue point id
    put32(s, 0);  // forward
    put32(s, start);
    put32(s, last);
    put32(s, 0);
    put32(s, 0);
    return s;
}

std::vector<uint8_t> riff(const std::vector<uint8_t>& chunks) {
    std::vector<uint8_t> v = {'R', 'I', 'F', 'F'};
    put32(v, chunks.size() + 4);
    v.insert(v.end(), {'W', 'A', 'V', 'E'});
    v.insert(v.end(), chunks.begin(), chunks.end());
    return v;
}

}  // namespace

TEST(WAV, SmplAfterAnOddSizedChunk) {
    std::vector<uint8_t> chunks;
    chunk(chunks, "fmt ", fmtChunk(1, 1, 22050, 16));
    // Five bytes, so a pad byte follows; the smpl chunk is only found past it.
    chunk(chunks, "LIST", {'I', 'N', 'F', 'O', 'x'});
    chunk(chunks, "smpl", smplChunk(28, 83));
    std::vector<uint8_t> data;
    for (unsigned i = 0; i < 112; i++) put16(data, uint16_t(int16_t(i * 100 - 5000)));
    chunk(chunks, "data", data);
    auto bytes = riff(chunks);

    PCSX::IO<PCSX::File> file(new PCSX::BufferFile(bytes.data(), bytes.size()));
    std::string error;
    const auto info = PCSX::WAV::parse(file, &error);
    ASSERT_TRUE(info.has_value()) << error;
    EXPECT_EQ(info->format, 1);
    EXPECT_EQ(info->channels, 1);
    EXPECT_EQ(info->sampleRate, 22050);
    EXPECT_EQ(info->frames(), 112);
    ASSERT_TRUE(info->loop.has_value());
    EXPECT_EQ(info->loop->start, 28);
    EXPECT_EQ(info->loop->end, 84);

    const auto pcm = PCSX::WAV::readMono16(file, *info);
    ASSERT_EQ(pcm.size(), 112);
    for (unsigned i = 0; i < 112; i++) EXPECT_EQ(pcm[i], int16_t(i * 100 - 5000)) << i;
}

TEST(WAV, SmplAfterAnOddSizedDataChunk) {
    // Three 8-bit mono samples: an odd data chunk, then the loop.
    std::vector<uint8_t> chunks;
    chunk(chunks, "fmt ", fmtChunk(1, 1, 8000, 8));
    chunk(chunks, "data", {0x80, 0xc0, 0x40});
    chunk(chunks, "smpl", smplChunk(1, 2));
    auto bytes = riff(chunks);

    PCSX::IO<PCSX::File> file(new PCSX::BufferFile(bytes.data(), bytes.size()));
    const auto info = PCSX::WAV::parse(file);
    ASSERT_TRUE(info.has_value());
    ASSERT_TRUE(info->loop.has_value());
    EXPECT_EQ(info->loop->start, 1);
    EXPECT_EQ(info->loop->end, 3);
    const auto pcm = PCSX::WAV::readMono16(file, *info);
    ASSERT_EQ(pcm.size(), 3);
    EXPECT_EQ(pcm[0], 0);
    EXPECT_EQ(pcm[1], 0x4000);
    EXPECT_EQ(pcm[2], -0x4000);
}

TEST(WAV, StereoIsAveraged) {
    std::vector<uint8_t> chunks;
    chunk(chunks, "fmt ", fmtChunk(1, 2, 44100, 16));
    std::vector<uint8_t> data;
    put16(data, 1000);
    put16(data, 3000);
    put16(data, uint16_t(-2000));
    put16(data, uint16_t(-4000));
    chunk(chunks, "data", data);
    auto bytes = riff(chunks);
    PCSX::IO<PCSX::File> file(new PCSX::BufferFile(bytes.data(), bytes.size()));
    const auto info = PCSX::WAV::parse(file);
    ASSERT_TRUE(info.has_value());
    EXPECT_FALSE(info->loop.has_value());
    const auto pcm = PCSX::WAV::readMono16(file, *info);
    ASSERT_EQ(pcm.size(), 2);
    EXPECT_EQ(pcm[0], 2000);
    EXPECT_EQ(pcm[1], -3000);
}

TEST(WAV, FloatNaNIsSilence) {
    std::vector<uint8_t> chunks;
    chunk(chunks, "fmt ", fmtChunk(3, 1, 48000, 32));
    std::vector<uint8_t> data;
    put32(data, 0x3f000000);  // 0.5
    put32(data, 0x7fc00000);  // NaN
    put32(data, 0xbf800000);  // -1.0
    chunk(chunks, "data", data);
    auto bytes = riff(chunks);
    PCSX::IO<PCSX::File> file(new PCSX::BufferFile(bytes.data(), bytes.size()));
    const auto info = PCSX::WAV::parse(file);
    ASSERT_TRUE(info.has_value());
    const auto pcm = PCSX::WAV::readMono16(file, *info);
    ASSERT_EQ(pcm.size(), 3);
    EXPECT_EQ(pcm[0], 16384);
    EXPECT_EQ(pcm[1], 0);
    EXPECT_EQ(pcm[2], -32768);

    // Infinities of opposite signs on two channels average to NaN.
    chunks.clear();
    chunk(chunks, "fmt ", fmtChunk(3, 2, 48000, 32));
    data.clear();
    put32(data, 0x7f800000);  // +inf
    put32(data, 0xff800000);  // -inf
    chunk(chunks, "data", data);
    bytes = riff(chunks);
    PCSX::IO<PCSX::File> stereoFile(new PCSX::BufferFile(bytes.data(), bytes.size()));
    const auto stereo = PCSX::WAV::parse(stereoFile);
    ASSERT_TRUE(stereo.has_value());
    const auto mixed = PCSX::WAV::readMono16(stereoFile, *stereo);
    ASSERT_EQ(mixed.size(), 1);
    EXPECT_EQ(mixed[0], 0);
}

TEST(WAV, NotAWave) {
    std::vector<uint8_t> bytes = {'R', 'I', 'F', 'F', 4, 0, 0, 0, 'A', 'V', 'I', ' '};
    PCSX::IO<PCSX::File> file(new PCSX::BufferFile(bytes.data(), bytes.size()));
    std::string error;
    EXPECT_FALSE(PCSX::WAV::parse(file, &error).has_value());
    EXPECT_FALSE(error.empty());
}
