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

#include "supportpsx/it-convert.h"

#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "supportpsx/it-module.h"

namespace {

void put16(std::vector<uint8_t>& v, unsigned x) {
    v.push_back(uint8_t(x));
    v.push_back(uint8_t(x >> 8));
}
void put32(std::vector<uint8_t>& v, uint32_t x) {
    put16(v, x & 0xffff);
    put16(v, x >> 16);
}
uint16_t get16(const std::vector<uint8_t>& v, size_t at) { return v[at] | (v[at + 1] << 8); }
uint32_t get32(const std::vector<uint8_t>& v, size_t at) { return get16(v, at) | (uint32_t(get16(v, at + 2)) << 16); }

struct TestSample {
    std::vector<uint8_t> data;
    uint32_t length = 0;
    uint8_t flags = 3, convert = 1;  // 16-bit signed
    uint32_t loopStart = 0, loopEnd = 0, sustainStart = 0, sustainEnd = 0;
    uint32_t c5speed = 8363;
};

struct TestCell {
    unsigned row, channel;
    int note;
    uint8_t instrument, effect, param;
};

struct TestSong {
    std::vector<TestSample> samples;
    std::vector<TestCell> cells;
    std::vector<std::pair<unsigned, std::string>> macros;  // 0 to 143
    std::vector<std::vector<uint8_t>> instruments;
    std::vector<uint8_t> orders = {0, 255};
    unsigned flags = 0x09;  // stereo, sample mode, linear slides
};

TestSample pcm16(unsigned length, std::function<int(unsigned)> f) {
    TestSample s;
    s.length = length;
    for (unsigned i = 0; i < length; i++) put16(s.data, uint16_t(int16_t(f(i))));
    return s;
}

std::vector<uint8_t> build(const TestSong& song) {
    std::vector<uint8_t> out = {'I', 'M', 'P', 'M'};
    out.resize(0x20);
    put16(out, song.orders.size());
    put16(out, song.instruments.size());
    put16(out, song.samples.size());
    put16(out, 1);
    put16(out, 0x0214);
    put16(out, 0x0214);
    put16(out, song.flags);
    put16(out, song.macros.empty() ? 0 : 8);
    for (uint8_t v : {128, 48, 6, 125, 128, 0}) out.push_back(v);
    out.resize(0x40);
    out.resize(0x80, 32);
    out.resize(0xc0, 64);
    out.insert(out.end(), song.orders.begin(), song.orders.end());
    std::vector<uint8_t> midi;
    if (!song.macros.empty()) {
        midi.resize(153 * 32);
        for (auto& [slot, text] : song.macros) memcpy(midi.data() + (9 + slot) * 32, text.data(), text.size());
    }
    size_t at = out.size() + 4 * (song.instruments.size() + song.samples.size() + 1) + midi.size();
    for (auto& ins : song.instruments) {
        put32(out, at);
        at += ins.size();
    }
    for (size_t i = 0; i < song.samples.size(); i++) put32(out, at + i * 0x50);
    std::vector<uint8_t> pattern;
    for (unsigned r = 0; r < 64; r++) {
        for (auto& c : song.cells) {
            if (c.row != r) continue;
            const uint8_t mask = (c.note >= 0 ? 1 : 0) | (c.instrument ? 2 : 0) | (c.effect ? 8 : 0);
            pattern.push_back(0x81 + c.channel);
            pattern.push_back(mask);
            if (mask & 1) pattern.push_back(c.note);
            if (mask & 2) pattern.push_back(c.instrument);
            if (mask & 8) pattern.push_back(c.effect), pattern.push_back(c.param);
        }
        pattern.push_back(0);
    }
    size_t dataAt = at + song.samples.size() * 0x50;
    put32(out, dataAt);
    out.insert(out.end(), midi.begin(), midi.end());
    for (auto& ins : song.instruments) out.insert(out.end(), ins.begin(), ins.end());
    dataAt += 8 + pattern.size();
    for (auto& s : song.samples) {
        const size_t start = out.size();
        for (char c : {'I', 'M', 'P', 'S'}) out.push_back(c);
        out.resize(start + 0x11);
        out.push_back(64);
        out.push_back(s.flags);
        out.push_back(64);
        out.resize(start + 0x2e);
        out.push_back(s.convert);
        out.push_back(32);
        for (uint32_t v :
             {s.length, s.loopStart, s.loopEnd, s.c5speed, s.sustainStart, s.sustainEnd, uint32_t(dataAt)}) {
            put32(out, v);
        }
        out.resize(start + 0x50);
        dataAt += s.data.size();
    }
    put16(out, pattern.size());
    put16(out, 64);
    put32(out, 0);
    out.insert(out.end(), pattern.begin(), pattern.end());
    for (auto& s : song.samples) out.insert(out.end(), s.data.begin(), s.data.end());
    return out;
}

struct Converted {
    bool ok = false;
    std::vector<uint8_t> song, samples;
    std::string log;
};

Converted convert(std::vector<uint8_t> data, PCSX::ITConvert::Options options = {}) {
    Converted c;
    options.log = [&](std::string_view text) { c.log += text; };
    PCSX::IO<PCSX::File> in(new PCSX::BufferFile(data.data(), data.size()));
    PCSX::IO<PCSX::File> song(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    PCSX::IO<PCSX::File> samples(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    c.ok = PCSX::ITConvert::convert(in, song, samples, options);
    c.song.resize(song->size());
    song->readAt(c.song.data(), c.song.size(), 0);
    c.samples.resize(samples->size());
    samples->readAt(c.samples.data(), c.samples.size(), 0);
    return c;
}

// Writes bits the way IT214 reads them, least significant first.
struct BitWriter {
    std::vector<uint8_t> bytes;
    unsigned used = 0;
    void write(uint32_t v, unsigned bits) {
        for (unsigned i = 0; i < bits; i++, used++) {
            if (used % 8 == 0) bytes.push_back(0);
            bytes.back() |= ((v >> i) & 1) << (used % 8);
        }
    }
};

// An instrument that plays every note on a sample.
std::vector<uint8_t> instrument(uint8_t sample) {
    std::vector<uint8_t> v = {'I', 'M', 'P', 'I'};
    v.resize(554);
    v[0x18] = 128;
    v[0x19] = 32 | 128;
    for (unsigned n = 0; n < 120; n++) v[0x40 + 2 * n] = n, v[0x41 + 2 * n] = sample;
    return v;
}

// Decodes SPU ADPCM blocks, the filter history running on from one to the next.
std::vector<int> decode(const std::vector<uint8_t>& adpcm, size_t first, size_t blocks) {
    static const int f0[5] = {0, 60, 115, 98, 122}, f1[5] = {0, 0, -52, -55, -60};
    std::vector<int> out;
    int h1 = 0, h2 = 0;
    for (size_t b = first; b < first + blocks; b++) {
        const uint8_t* p = adpcm.data() + b * 16;
        for (unsigned i = 0; i < 28; i++) {
            const int nibble = int16_t(((p[2 + i / 2] >> ((i & 1) * 4)) & 15) << 12) >> (p[0] & 15);
            const int s = std::clamp(nibble + ((h1 * f0[p[0] >> 4] + h2 * f1[p[0] >> 4] + 32) >> 6), -32768, 32767);
            h2 = h1;
            h1 = s;
            out.push_back(s);
        }
    }
    return out;
}

size_t samplesAt(const Converted& c) { return get32(c.song, 40); }

}  // namespace

TEST(ITModule, DecompressesEveryWidthChange) {
    // 8 bits: starts 9 bits wide, goes to 7 (values in the middle of the range announce a new width), to 4
    // (the lowest value does, with the width in 3 more bits), and back to 9
    BitWriter w;
    std::vector<int> deltas = {100, -90, 20, -30, 3, -2, 5, -120};
    w.write(100, 9);
    w.write(uint8_t(-90), 9);
    w.write(0x100 | (7 - 1), 9);
    w.write(20, 7);
    w.write(uint32_t(-30) & 127, 7);
    w.write((0xff >> 2) - 4 + 4, 7);
    w.write(3, 4);
    w.write(uint32_t(-2) & 15, 4);
    w.write(5, 4);
    w.write(8, 4);
    w.write(9 - 2, 3);
    w.write(uint8_t(-120), 9);
    TestSong song;
    for (bool twice : {false, true}) {
        TestSample s;
        put16(s.data, w.bytes.size());
        s.data.insert(s.data.end(), w.bytes.begin(), w.bytes.end());
        s.length = deltas.size();
        s.flags = 1 | 8;
        s.convert = twice ? 5 : 1;
        song.samples.push_back(s);
    }
    const auto data = build(song);
    PCSX::ITModule::Module m;
    ASSERT_TRUE(PCSX::ITModule::load(data.data(), data.size(), m)) << m.error;
    int8_t d1 = 0, d2 = 0;
    ASSERT_EQ(m.samples[0].pcm.size(), deltas.size());
    ASSERT_EQ(m.samples[1].pcm.size(), deltas.size());
    for (size_t i = 0; i < deltas.size(); i++) {
        d1 = int8_t(d1 + deltas[i]);
        d2 = int8_t(d2 + d1);
        EXPECT_EQ(m.samples[0].pcm[i], d1 * 256) << i;
        EXPECT_EQ(m.samples[1].pcm[i], d2 * 256) << i;
    }
}

TEST(ITModule, RefusesDamagedFiles) {
    TestSong song;
    song.samples.push_back(pcm16(100, [](unsigned i) { return int(i); }));
    song.cells = {{0, 0, 60, 1, 0, 0}};
    const auto data = build(song);
    PCSX::ITModule::Module whole;
    ASSERT_TRUE(PCSX::ITModule::load(data.data(), data.size(), whole)) << whole.error;
    for (size_t size = 0; size < data.size(); size++) {
        // on its own, for a read past the end to be seen by a sanitizer
        std::vector<uint8_t> cut(data.begin(), data.begin() + size);
        PCSX::ITModule::Module m;
        EXPECT_FALSE(PCSX::ITModule::load(cut.data(), cut.size(), m)) << size;
        EXPECT_FALSE(m.error.empty());
    }
}

TEST(ITModule, RefusesTablesThatAskForTooMuch) {
    TestSong song;
    song.samples.push_back(pcm16(100, [](unsigned i) { return int(i); }));
    song.macros = {{0, "F07D0101F7"}};
    auto data = build(song);
    PCSX::ITModule::Module m;
    ASSERT_TRUE(PCSX::ITModule::load(data.data(), data.size(), m)) << m.error;
    // the module that was there before is replaced
    ASSERT_TRUE(PCSX::ITModule::load(data.data(), data.size(), m)) << m.error;
    EXPECT_EQ(m.samples.size(), 1);
    EXPECT_EQ(m.patterns.size(), 1);
    EXPECT_EQ(m.macros.size(), 144);

    // the header says there are macros, and the file ends in them
    std::vector<uint8_t> cut(data.begin(), data.begin() + 0xc0 + song.orders.size() + 8 + 100);
    cut[0x24] = cut[0x26] = 0;
    EXPECT_FALSE(PCSX::ITModule::load(cut.data(), cut.size(), m));
    EXPECT_EQ(m.error, "truncated macros");

    // 65535 empty patterns are only a table of zeroes in the file
    std::vector<uint8_t> big(data.begin(), data.begin() + 0xc0);
    big[0x20] = big[0x21] = big[0x24] = big[0x25] = big[0x2e] = 0;
    big[0x26] = big[0x27] = 0xff;
    big.resize(0xc0 + 4 * 65535);
    EXPECT_FALSE(PCSX::ITModule::load(big.data(), big.size(), m));
    EXPECT_EQ(m.error, "too many patterns");
}

TEST(ITConvert, WritesTheDocumentedFormat) {
    TestSong song;
    song.samples.push_back(pcm16(280, [](unsigned i) { return int(i) * 40 - 5600; }));
    song.cells = {{0, 2, 60, 1, 4, 0x12}, {3, 0, 255, 0, 0, 0}};
    const auto c = convert(build(song));
    ASSERT_TRUE(c.ok) << c.log;
    EXPECT_EQ(memcmp(c.song.data(), "PSIT", 4), 0);
    EXPECT_EQ(get16(c.song, 4), 1);
    EXPECT_EQ(get16(c.song, 6), 216);
    EXPECT_EQ(c.song[8], 3);  // channels
    EXPECT_EQ(c.song[9], 1);  // linear slides
    const size_t pattern = get32(c.song, get32(c.song, 32));
    const std::vector<uint8_t> expected = {0x83, 11, 60, 1, 4, 0x12, 0, 0, 0, 0x81, 1, 255, 0};
    EXPECT_EQ(std::vector<uint8_t>(c.song.begin() + pattern, c.song.begin() + pattern + expected.size()), expected);
    // one-shot: ten blocks, then a silent one that loops on itself
    ASSERT_EQ(c.samples.size(), 11 * 16);
    EXPECT_EQ(c.samples[10 * 16 + 1], 7);
    EXPECT_EQ(get32(c.song, samplesAt(c) + 8), 280);
    EXPECT_EQ(get32(c.song, samplesAt(c) + 36), 65536);
}

TEST(ITConvert, StretchesASampleForItsLoopToTakeWholeBlocks) {
    TestSong song;
    auto s = pcm16(5000, [](unsigned i) { return (i % 100) * 200 - 10000; });
    s.flags |= 0x10;
    s.loopStart = 1000;
    s.loopEnd = 5000;
    song.samples.push_back(s);
    song.cells = {{0, 0, 60, 1, 0, 0}};
    const auto c = convert(build(song));
    ASSERT_TRUE(c.ok) << c.log;
    const size_t at = samplesAt(c);
    // 4000 samples are 142.86 blocks: 143, or 4004 samples, a stretch of 1.001
    EXPECT_EQ(get32(c.song, at + 16), 4004);
    EXPECT_NEAR(get32(c.song, at + 36), 65536 * 1.001, 1);
    EXPECT_EQ(get32(c.song, at + 12) % 28, 0);
    const size_t loopBlock = get32(c.song, at + 12) / 28, blocks = c.samples.size() / 16;
    EXPECT_EQ(blocks - loopBlock, 143);
    EXPECT_EQ(c.samples[loopBlock * 16 + 1], 6);
    EXPECT_EQ(c.samples[(blocks - 1) * 16 + 1], 3);
}

TEST(ITConvert, StoresASustainLoopAndItsTail) {
    TestSong song;
    auto s = pcm16(1400, [](unsigned i) { return (i % 28) * 700 - 9800; });
    s.flags |= 0x20;
    s.sustainStart = 280;
    s.sustainEnd = 560;
    song.samples.push_back(s);
    song.cells = {{0, 0, 60, 1, 0, 0}, {8, 0, 255, 0, 0, 0}};
    auto c = convert(build(song));
    ASSERT_TRUE(c.ok) << c.log;
    const size_t at = samplesAt(c);
    EXPECT_EQ(c.song[at + 40], 4);
    EXPECT_EQ(get32(c.song, at + 24), 20 * 16);  // tail offset
    EXPECT_EQ(get32(c.song, at + 28), 0);
    ASSERT_EQ(c.samples.size(), 50 * 16);
    EXPECT_EQ(c.samples[10 * 16 + 1], 6);
    EXPECT_EQ(c.samples[19 * 16 + 1], 3);
    // the last block turns the voice off instead of going to the repeat address
    EXPECT_EQ(c.samples[49 * 16 + 1], 1);
    // with nothing to leave the loop, there is no tail to store
    song.cells.pop_back();
    c = convert(build(song));
    ASSERT_TRUE(c.ok) << c.log;
    EXPECT_EQ(c.song[samplesAt(c) + 40], 1);
    EXPECT_EQ(c.samples.size(), 20 * 16);
}

TEST(ITConvert, CompilesMacros) {
    TestSong song;
    song.samples.push_back(pcm16(280, [](unsigned) { return 0; }));
    song.cells = {{0, 1, 60, 1, 26, 0x80}, {1, 1, 60, 1, 26, 0x10}, {2, 1, 60, 1, 26, 0x81}};
    song.macros = {{16, "F07D 01 2A 0201 F7"}, {0, "F07D06z"}, {17, "F0F000z"}};
    auto c = convert(build(song));
    ASSERT_TRUE(c.ok) << c.log;
    EXPECT_NE(c.log.find("Dropped: 1 Zxx"), std::string::npos) << c.log;
    const size_t at = get32(c.song, 44);
    ASSERT_NE(at, 0);
    const size_t z80 = at + get16(c.song, at + 32), sf0 = at + get16(c.song, at);
    EXPECT_EQ(std::vector<uint8_t>(c.song.begin() + z80, c.song.begin() + z80 + 5),
              (std::vector<uint8_t>{1, 0x2a, 2, 1, 0}));
    EXPECT_EQ(std::vector<uint8_t>(c.song.begin() + sf0, c.song.begin() + sf0 + 2), (std::vector<uint8_t>{0x86, 0}));
    EXPECT_EQ(get16(c.song, at + 34), 0);
    EXPECT_EQ(get32(c.song, 52), 2);  // channel 2 is pitch modulated

    song.macros[0].second = "F07D 0C 00";
    c = convert(build(song));
    EXPECT_FALSE(c.ok);
    EXPECT_NE(c.log.find("Z80"), std::string::npos) << c.log;
    song.macros[0].second = "F07D 0201";
    song.cells[0].channel = 0;
    c = convert(build(song));
    EXPECT_FALSE(c.ok);
    EXPECT_NE(c.log.find("Channel 1"), std::string::npos) << c.log;
}

TEST(ITConvert, KeepsTheReverbAreaFree) {
    TestSong song;
    song.samples.push_back(pcm16(860000, [](unsigned i) { return int(i % 1000); }));
    song.cells = {{0, 0, 60, 1, 0, 0}};
    const auto data = build(song);
    PCSX::ITConvert::Options options;
    EXPECT_TRUE(convert(data, options).ok);
    options.reverb = 3;
    EXPECT_FALSE(convert(data, options).ok);
    options.fit = true;
    const auto c = convert(data, options);
    ASSERT_TRUE(c.ok) << c.log;
    const size_t at = get32(c.song, 48);
    ASSERT_NE(at, 0);
    EXPECT_LE(0x1010 + c.samples.size(), get16(c.song, at + 64) * 8);
    EXPECT_EQ(get32(c.song, samplesAt(c) + 36), 32768);
}

TEST(ITModule, DecompressesSixteenBits) {
    // 17 bits wide, then 9 (a value in the bit above the sample), then 5 and back to 17
    BitWriter w;
    const std::vector<int> deltas = {20000, -25000, 200, -240, 9, -15, 30000};
    w.write(20000, 17);
    w.write(uint16_t(-25000), 17);
    w.write(0x10000 | (9 - 1), 17);
    w.write(200, 9);
    w.write(uint32_t(-240) & 511, 9);
    w.write((0xffff >> 8) - 8 + 5, 9);
    w.write(9, 5);
    w.write(uint32_t(-15) & 31, 5);
    w.write(16, 5);
    w.write(17 - 2, 4);
    w.write(30000, 17);
    TestSample s;
    put16(s.data, w.bytes.size());
    s.data.insert(s.data.end(), w.bytes.begin(), w.bytes.end());
    s.length = deltas.size();
    s.flags = 1 | 2 | 8;
    TestSong song;
    song.samples.push_back(s);
    const auto data = build(song);
    PCSX::ITModule::Module m;
    ASSERT_TRUE(PCSX::ITModule::load(data.data(), data.size(), m)) << m.error;
    ASSERT_EQ(m.samples[0].pcm.size(), deltas.size());
    int16_t sum = 0;
    for (size_t i = 0; i < deltas.size(); i++) EXPECT_EQ(m.samples[0].pcm[i], sum = int16_t(sum + deltas[i])) << i;
}

TEST(ITModule, ReadsEverySampleEncoding) {
    const std::vector<int> wanted = {0, 5120, -5120, 32512, -32768, 256};
    TestSong song;
    auto add = [&](uint8_t flags, uint8_t convert, std::vector<uint8_t> data) {
        TestSample s;
        s.data = std::move(data);
        s.length = wanted.size();
        s.flags = flags;
        s.convert = convert;
        song.samples.push_back(s);
    };
    std::vector<uint8_t> v8, u8, d8, be, d16, stereo;
    int previous = 0;
    for (int v : wanted) {
        v8.push_back(uint8_t(v >> 8));
        u8.push_back(uint8_t((v >> 8) + 128));
        d8.push_back(uint8_t((v - previous) >> 8));
        be.push_back(uint8_t(v >> 8));
        be.push_back(uint8_t(v));
        put16(d16, uint16_t(v - previous));
        put16(stereo, uint16_t(v + 32));
        previous = v;
    }
    for (int v : wanted) put16(stereo, uint16_t(v - 32));
    stereo[2 * 4] = stereo[2 * 10] = 0;  // -32768 on both sides
    stereo[2 * 4 + 1] = stereo[2 * 10 + 1] = 0x80;
    add(1, 1, v8);
    add(1, 0, u8);
    add(1, 4, d8);
    add(3, 3, be);
    add(3, 4, d16);
    add(7, 1, stereo);
    const auto data = build(song);
    PCSX::ITModule::Module m;
    ASSERT_TRUE(PCSX::ITModule::load(data.data(), data.size(), m)) << m.error;
    for (size_t s = 0; s < m.samples.size(); s++) {
        EXPECT_EQ(std::vector<int>(m.samples[s].pcm.begin(), m.samples[s].pcm.end()), wanted) << s;
    }
}

TEST(ITConvert, ConvertsInstruments) {
    TestSong song;
    song.flags = 0x0d;
    for (unsigned i = 0; i < 3; i++) song.samples.push_back(pcm16(280, [](unsigned i) { return int(i) * 10; }));
    song.instruments = {instrument(1), instrument(2)};
    auto& ins = song.instruments[0];
    ins[0x11] = 3;  // New Note Action
    ins[0x14] = 0x34;
    ins[0x15] = 0x02;         // fadeout
    ins[0x40 + 2 * 60] = 48;  // C-5 plays C-4
    const uint8_t envelope[] = {1 | 2, 3, 1, 2, 0, 0, 64, 0, 0, 32, 10, 0, 16, 0x2c, 1};
    std::copy(std::begin(envelope), std::end(envelope), ins.begin() + 0x130);
    song.instruments[1][0x3b] = 0xff;  // resonance
    // the second one comes in alone, on the note that plays
    song.cells = {{0, 0, 60, 1, 0, 0}, {4, 0, -1, 2, 0, 0}};
    PCSX::ITConvert::Options options;
    options.dropUnused = true;
    const auto c = convert(build(song), options);
    ASSERT_TRUE(c.ok) << c.log;
    const size_t at = get32(c.song, 36);
    EXPECT_EQ(c.song[at], 3);
    EXPECT_EQ(get16(c.song, at + 4), 0x234);
    EXPECT_EQ(c.song[at + 12 + 2 * 60], 48);
    EXPECT_EQ(c.song[at + 13 + 2 * 60], 1);
    const size_t env = at + 252;
    EXPECT_EQ(c.song[env], 3);
    EXPECT_EQ(c.song[env + 1], 3);
    EXPECT_EQ(c.song[env + 3], 2);
    EXPECT_EQ(c.song[env + 7], 32);
    EXPECT_EQ(get16(c.song, env + 32 + 4), 300);
    EXPECT_NE(get32(c.song, samplesAt(c) + 48 + 4), 0);
    EXPECT_EQ(get32(c.song, samplesAt(c) + 96 + 4), 0);
    EXPECT_NE(c.log.find("Dropped: instrument 2"), std::string::npos) << c.log;
}

TEST(ITConvert, StoredSamplesSoundLikeTheOriginal) {
    // a slow ramp in the ping-pong loop, so every sample tells its position
    TestSong song;
    auto s = pcm16(840, [](unsigned i) { return int(i) * 24 - 10000; });
    s.flags |= 0x10 | 0x20 | 0x40 | 0x80;
    s.sustainStart = 280;
    s.sustainEnd = 420;
    s.loopStart = 560;
    s.loopEnd = 700;
    song.samples.push_back(s);
    song.cells = {{0, 0, 60, 1, 0, 0}, {8, 0, 255, 0, 0, 0}};
    PCSX::ITConvert::Options options;
    options.amplification = 256;
    const auto c = convert(build(song), options);
    ASSERT_TRUE(c.ok) << c.log;
    const size_t at = samplesAt(c);
    const double scale = get32(c.song, at + 36) / 65536.0;
    const size_t head = get32(c.song, at + 32), tail = c.samples.size() / 16 * 28 - head;
    const auto pcm = decode(c.samples, 0, c.samples.size() / 16);
    auto pingPong = [](double p, double start, double end) {
        if (p < end) return p;
        const double q = std::fmod(p - start, 2 * (end - start) - 1);
        return q < end - start ? start + q : end - 1 - (q - (end - start));
    };
    // the mean error: blocks without a filter only have 4 bits for the whole range
    double error = 0;
    for (size_t i = 0; i < head; i++) error += std::abs(pcm[i] - (pingPong(i / scale, 280, 420) * 24 - 10000));
    EXPECT_LT(error / head, 120);
    // the tail goes on from the point of the sustain loop the head ends at, forward
    const double into = std::fmod(get32(c.song, at + 12) / scale - 280, 279);
    const double start = into < 140 ? 280 + into : 419 - (into - 140);
    const size_t checked = std::min<size_t>(tail, 1400);
    error = 0;
    for (size_t i = 0; i < checked; i++) {
        error += std::abs(pcm[head + i] - (pingPong(start + i / scale, 560, 700) * 24 - 10000));
    }
    EXPECT_LT(error / checked, 120);
}

TEST(ITConvert, LowersTheRateOfASampleThatPlaysTooHigh) {
    TestSong song;
    song.samples.push_back(pcm16(2800, [](unsigned i) { return int(8000 * std::sin(i * 0.02)); }));
    song.samples[0].c5speed = 44100;
    song.cells = {{0, 0, 60 + 26, 1, 0, 0}};
    const auto c = convert(build(song));
    ASSERT_TRUE(c.ok) << c.log;
    EXPECT_EQ(get32(c.song, samplesAt(c) + 36), 32768);
    EXPECT_EQ(get32(c.song, samplesAt(c) + 8), 1400);
    const auto pcm = decode(c.samples, 0, 50);
    for (size_t i = 100; i < 1300; i++) ASSERT_NEAR(pcm[i], 7000 * std::sin(i * 0.04), 200) << i;
}

TEST(ITConvert, FollowsTheSongToFindUnusedSamples) {
    TestSong song;
    song.samples.push_back(pcm16(280, [](unsigned) { return 0; }));
    song.samples.push_back(pcm16(560, [](unsigned) { return 0; }));
    // Row 0 breaks to row 32 of the next order: the note there is instrument 1's, and the 2 on row 1 is skipped.
    song.cells = {{0, 0, -1, 1, 3, 32}, {1, 0, -1, 2, 0, 0}, {32, 0, 60, 0, 0, 0}};
    song.orders = {0, 0, 255};
    PCSX::ITConvert::Options options;
    options.dropUnused = true;
    const auto onlyKeepsTheFirst = [&]() {
        const auto c = convert(build(song), options);
        ASSERT_TRUE(c.ok) << c.log;
        EXPECT_NE(get32(c.song, samplesAt(c) + 4), 0) << c.log;
        EXPECT_EQ(get32(c.song, samplesAt(c) + 48 + 4), 0) << c.log;
    };
    onlyKeepsTheFirst();

    // the same, on an order the song jumps over
    song.cells = {{0, 0, 60, 1, 2, 0}};
    song.orders = {0, 1, 255};
    onlyKeepsTheFirst();

    // Two channels that loop over the same rows a different number of times never get past them.
    song.cells = {{0, 0, 60, 1, 0, 0}, {2, 0, -1, 0, 19, 0xb1}, {2, 1, -1, 0, 19, 0xb2}, {5, 0, 60, 2, 0, 0}};
    song.orders = {0, 255};
    const auto c = convert(build(song), options);
    ASSERT_TRUE(c.ok) << c.log;
}

TEST(ITConvert, SkipsCellsWithoutASample) {
    TestSong song;
    for (unsigned i = 0; i < 2; i++) song.samples.push_back(pcm16(280, [](unsigned) { return 0; }));
    song.instruments = {instrument(1), instrument(2)};
    song.instruments[0][0x41 + 2 * 62] = 0;
    song.flags = 0x0d;
    song.orders = {0, 255};
    PCSX::ITConvert::Options options;
    options.dropUnused = true;
    // the jump next to the note without a sample doesn't happen, unless the instrument isn't in the cell
    for (const uint8_t ins : {1, 0}) {
        song.cells = {{0, 0, 60, 1, 0, 0}, {1, 0, 62, ins, 2, 0}, {2, 1, 60, 2, 0, 0}};
        song.cells.push_back({3, 0, -1, 0, 2, 0});
        const auto c = convert(build(song), options);
        ASSERT_TRUE(c.ok) << c.log;
        EXPECT_NE(get32(c.song, samplesAt(c) + 4), 0) << c.log;
        EXPECT_EQ(get32(c.song, samplesAt(c) + 48 + 4) != 0, ins == 1) << c.log;
    }
}

TEST(ITConvert, OldEffectsStartANoteAgainAtAKeyOff) {
    TestSong song;
    for (unsigned i = 0; i < 2; i++) song.samples.push_back(pcm16(280, [](unsigned) { return 0; }));
    song.instruments = {instrument(1), instrument(2)};
    song.orders = {0, 255};
    song.cells = {{0, 0, 60, 1, 0, 0}, {8, 0, 255, 2, 0, 0}};
    PCSX::ITConvert::Options options;
    options.dropUnused = true;
    for (const bool old : {false, true}) {
        song.flags = old ? 0x1d : 0x0d;
        const auto c = convert(build(song), options);
        ASSERT_TRUE(c.ok) << c.log;
        EXPECT_NE(get32(c.song, samplesAt(c) + 4), 0) << c.log;
        EXPECT_EQ(get32(c.song, samplesAt(c) + 48 + 4) != 0, old) << c.log;
    }
}

TEST(ITConvert, KeepsTheSampleThroughTonePortamento) {
    TestSong song;
    for (unsigned i = 0; i < 2; i++) song.samples.push_back(pcm16(2800, [](unsigned) { return 0; }));
    song.samples[0].c5speed = 44100;
    song.instruments = {instrument(1)};
    song.instruments[0][0x41 + 2 * 86] = 2;
    song.flags = 0x0d;
    // the first sample slides up to a note that has the second one, and has to be stored at half its rate for that
    song.cells = {{0, 0, 60, 1, 0, 0}, {1, 0, 86, 0, 7, 0xff}};
    const auto c = convert(build(song));
    ASSERT_TRUE(c.ok) << c.log;
    EXPECT_EQ(get32(c.song, samplesAt(c) + 36), 32768) << c.log;
}

TEST(ITConvert, RefusesLoopsThatTakeTooLongToGoThrough) {
    TestSong song;
    song.samples.push_back(pcm16(280, [](unsigned) { return 0; }));
    // every channel's loop goes around all of those before it 16 times
    auto nested = [&](unsigned loops) {
        song.cells = {{0, 6, 60, 1, 0, 0}};
        for (unsigned i = 0; i < loops; i++) song.cells.push_back({0, i, -1, 0, 19, 0xb0});
        for (unsigned i = 0; i < loops; i++) song.cells.push_back({i + 1, i, -1, 0, 19, 0xbf});
        return convert(build(song));
    };
    auto c = nested(3);
    EXPECT_TRUE(c.ok) << c.log;
    c = nested(6);
    EXPECT_FALSE(c.ok) << c.log;
    EXPECT_NE(c.log.find("nested pattern loops"), std::string::npos) << c.log;
}

TEST(ITConvert, GoesThroughLongOrderLists) {
    TestSong song;
    song.samples.push_back(pcm16(280, [](unsigned) { return 0; }));
    song.cells = {{0, 0, 60, 1, 0, 0}};
    song.orders = {0};
    song.orders.resize(258, 254);
    const auto c = convert(build(song));
    ASSERT_TRUE(c.ok) << c.log;
    EXPECT_EQ(get16(c.song, 16), 258);
}

TEST(ITConvert, KeepsOrdersPastAnEndMarker) {
    TestSong song;
    song.samples.push_back(pcm16(280, [](unsigned) { return 0; }));
    song.cells = {{0, 0, 60, 1, 0, 0}};
    song.orders = {0, 255, 7, 0, 255, 255};
    const auto c = convert(build(song));
    ASSERT_TRUE(c.ok) << c.log;
    const size_t at = get32(c.song, 28);
    ASSERT_EQ(get16(c.song, 16), 4);
    EXPECT_EQ(std::vector<uint8_t>(c.song.begin() + at, c.song.begin() + at + 4), (std::vector<uint8_t>{0, 255, 1, 0}));
    EXPECT_EQ(get16(c.song, 18), 2);
}
