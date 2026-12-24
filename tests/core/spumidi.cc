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

#include "core/spumidi.h"

#include <cmath>
#include <map>
#include <string>
#include <vector>

#include "gtest/gtest.h"

using namespace PCSX::SPUMidi;
using Event = PCSX::SPULogger::Event;
using Kind = PCSX::SPULogger::Kind;

namespace {

constexpr double c_clock = 1000.0;  // one cycle is one millisecond

struct Message {
    uint32_t tick;
    std::vector<uint8_t> bytes;  // status byte first; for a meta event, ff, the type, then the payload
};

// Reads a file back; the first track is the conductor's.
std::vector<std::vector<Message>> parse(const std::vector<uint8_t>& d) {
    std::vector<std::vector<Message>> tracks;
    auto u32 = [&](size_t at) {
        return uint32_t(d.at(at)) << 24 | d.at(at + 1) << 16 | d.at(at + 2) << 8 | d.at(at + 3);
    };
    EXPECT_EQ(std::string(d.begin(), d.begin() + 4), "MThd");
    EXPECT_EQ(u32(4), 6u);
    EXPECT_EQ(d.at(9), 1);
    EXPECT_EQ(d.at(12) << 8 | d.at(13), 960);
    size_t pos = 14;
    while (pos < d.size()) {
        EXPECT_EQ(std::string(d.begin() + pos, d.begin() + pos + 4), "MTrk");
        const size_t end = pos + 8 + u32(pos + 4);
        pos += 8;
        auto length = [&]() {
            uint32_t v = 0;
            uint8_t b;
            do {
                b = d.at(pos++);
                v = v << 7 | (b & 0x7f);
            } while (b & 0x80);
            return v;
        };
        auto& track = tracks.emplace_back();
        uint32_t tick = 0;
        while (pos < end) {
            tick += length();
            Message m{tick, {d.at(pos++)}};
            size_t payload = (m.bytes[0] & 0xf0) == 0xc0 ? 1 : 2;
            if (m.bytes[0] == 0xff) {
                m.bytes.push_back(d.at(pos++));
                payload = length();
            }
            for (size_t i = 0; i < payload; i++) m.bytes.push_back(d.at(pos++));
            track.push_back(std::move(m));
        }
        EXPECT_EQ(pos, end);
        EXPECT_EQ(track.back().bytes, (std::vector<uint8_t>{0xff, 0x2f}));
    }
    EXPECT_EQ(tracks.size(), size_t(d.at(10) << 8 | d.at(11)));
    return tracks;
}

struct Played {
    uint32_t start, end;
    int key, velocity;
    // As they stand when the note starts.
    int program, bend, pan, expression;
};

std::vector<Played> notesOf(const std::vector<Message>& track) {
    std::vector<Played> notes;
    int program = -1, bend = 8192;
    std::map<int, int> controllers;
    for (auto& m : track) {
        switch (m.bytes[0] & 0xf0) {
            case 0x80:
                EXPECT_FALSE(notes.empty());
                EXPECT_EQ(notes.back().end, UINT32_MAX) << "a note off with no note";
                EXPECT_EQ(notes.back().key, m.bytes[1]);
                notes.back().end = m.tick;
                break;
            case 0x90:
                if (!notes.empty()) EXPECT_NE(notes.back().end, UINT32_MAX) << "two notes at once in a voice";
                notes.push_back(
                    {m.tick, UINT32_MAX, m.bytes[1], m.bytes[2], program, bend, controllers[10], controllers[11]});
                break;
            case 0xb0:
                controllers[m.bytes[1]] = m.bytes[2];
                break;
            case 0xc0:
                program = m.bytes[1] + controllers[0] * 128;
                break;
            case 0xe0:
                bend = m.bytes[1] | m.bytes[2] << 7;
                break;
        }
    }
    return notes;
}

struct Capture {
    std::vector<Event> events;
    Options options;
    Capture() {
        options.clock = c_clock;
        options.instruments[0x1000] = {.program = 0, .note = 60.0, .length = 0};
        options.instruments[0x2000] = {.program = 130, .note = 69.25, .length = 0};
        options.instruments[0x3000] = {.program = 2, .note = 60.0, .length = 22050};
        for (unsigned v = 0; v < c_voices; v++) options.registers[v * 8] = options.registers[v * 8 + 1] = 0x3fff;
    }
    Capture& on(uint64_t ms, uint8_t voice, uint32_t address, uint16_t pitch) {
        Event e;
        e.cycle = ms, e.kind = Kind::KeyOn, e.voice = voice, e.address = address, e.value = pitch;
        events.push_back(e);
        return *this;
    }
    Capture& off(uint64_t ms, uint8_t voice) {
        Event e;
        e.cycle = ms, e.kind = Kind::KeyOff, e.voice = voice;
        events.push_back(e);
        return *this;
    }
    Capture& reg(uint64_t ms, uint32_t offset, uint16_t value) {
        Event e;
        e.cycle = ms, e.kind = Kind::RegWrite, e.address = offset, e.value = value;
        events.push_back(e);
        return *this;
    }
};

}  // namespace

TEST(SPUMidi, NotesAreWhatTheVoicesSounded) {
    Capture c;
    c.on(0, 0, 0x1000, 0x1000)
        .off(500, 0)
        .on(1000, 0, 0x1000, 0x2000)
        .off(1250, 0)
        .on(2000, 0, 0x2000, 0x1000)
        .off(2500, 0);
    const auto result = write(c.events, c.options);
    EXPECT_EQ(result.notes, 3u);
    const auto tracks = parse(result.data);
    ASSERT_EQ(tracks.size(), 2u);
    const auto notes = notesOf(tracks[1]);
    ASSERT_EQ(notes.size(), 3u);
    // Raw time is 120 beats per minute: 1920 ticks a second.
    EXPECT_EQ(notes[0].start, 0u);
    EXPECT_EQ(notes[0].end, 960u);
    EXPECT_EQ(notes[0].key, 60);
    EXPECT_EQ(notes[0].bend, 8192);
    EXPECT_EQ(notes[0].program, 0);
    EXPECT_EQ(notes[1].start, 1920u);
    EXPECT_EQ(notes[1].end, 2400u);
    EXPECT_EQ(notes[1].key, 72);
    EXPECT_EQ(notes[2].key, 69);
    EXPECT_EQ(notes[2].program, 130);
    EXPECT_NEAR((notes[2].bend - 8192) * 24.0 / 8192, 0.25, 0.003);
}

TEST(SPUMidi, PitchWritesBendTheHeldNote) {
    Capture c;
    c.on(0, 3, 0x1000, 0x1000);
    c.reg(100, 3 * 16 + 4, uint16_t(std::lround(0x1000 * std::exp2(2.0 / 12))));
    c.reg(200, 3 * 16 + 4, 0x0100);  // four octaves down is out of the bend's range
    c.off(300, 3);
    c.reg(400, 3 * 16 + 4, 0x2000);  // after the key-off, this bends nothing
    const auto tracks = parse(write(c.events, c.options).data);
    const auto notes = notesOf(tracks.at(1));
    ASSERT_EQ(notes.size(), 2u);
    EXPECT_EQ(notes[0].end, 384u);
    EXPECT_EQ(notes[1].start, 384u);
    EXPECT_EQ(notes[1].key, 12);
    EXPECT_EQ(notes[1].bend, 8192);
    std::vector<std::pair<uint32_t, int>> bends;
    for (auto& m : tracks[1]) {
        if ((m.bytes[0] & 0xf0) == 0xe0) bends.push_back({m.tick, m.bytes[1] | m.bytes[2] << 7});
    }
    ASSERT_EQ(bends.size(), 2u);
    EXPECT_EQ(bends[0].first, 192u);
    EXPECT_NEAR((bends[0].second - 8192) * 24.0 / 8192, 2.0, 0.01);
    EXPECT_EQ(bends[1], (std::pair<uint32_t, int>{384u, 8192}));
}

TEST(SPUMidi, VolumeIsVelocityPanAndExpression) {
    Capture c;
    // Half amplitude, on the left only, in opposite phase.
    c.reg(0, 0, uint16_t(-0x2000) & 0x7fff).reg(0, 2, 0).on(0, 0, 0x1000, 0x1000).off(100, 0);
    // Fades in from nothing to full: the velocity is the peak, and expression starts at nothing.
    c.reg(200, 0, 0).on(200, 0, 0x1000, 0x1000).reg(300, 0, 0x3fff).reg(300, 2, 0x3fff).off(400, 0);
    const auto tracks = parse(write(c.events, c.options).data);
    const auto notes = notesOf(tracks.at(1));
    ASSERT_EQ(notes.size(), 2u);
    EXPECT_EQ(notes[0].velocity, 90);
    EXPECT_EQ(notes[0].pan, 0);
    EXPECT_EQ(notes[0].expression, 127);
    EXPECT_EQ(notes[1].velocity, 127);
    EXPECT_EQ(notes[1].pan, 64);
    EXPECT_EQ(notes[1].expression, 0);
    bool full = false;
    for (auto& m : tracks[1]) {
        if (m.tick == 576 && m.bytes == std::vector<uint8_t>{0xb0, 11, 127}) full = true;
    }
    EXPECT_TRUE(full);
}

TEST(SPUMidi, OneShotsEndWithTheirSample) {
    Capture c;
    // Half a second of samples, played twice as fast.
    c.on(0, 0, 0x3000, 0x2000).off(1000, 0);
    const auto notes = notesOf(parse(write(c.events, c.options).data).at(1));
    ASSERT_EQ(notes.size(), 1u);
    EXPECT_EQ(notes[0].end, 480u);
}

TEST(SPUMidi, NoiseAndUnknownSamplesAreCountedOut) {
    Capture c;
    c.reg(0, 0x194, 1).on(0, 0, 0x1000, 0x1000).on(0, 1, 0x9000, 0x1000);
    auto result = write(c.events, c.options);
    EXPECT_TRUE(result.data.empty());
    EXPECT_EQ(result.noise, 1u);
    EXPECT_EQ(result.unknown, 1u);
    // Out of noise mode, and with a pitch that only comes 100ms after the key-on. The other voice starts the file.
    c.reg(100, 0x194, 0).on(100, 2, 0x1000, 0x1000).on(100, 0, 0x1000, 0).reg(200, 4, 0x1000).off(300, 0);
    const auto notes = notesOf(parse(write(c.events, c.options).data).at(1));
    ASSERT_EQ(notes.size(), 1u);
    EXPECT_EQ(notes[0].start, 192u);
}

TEST(SPUMidi, EveryVoiceHasItsOwnPortAndChannel) {
    Capture c;
    for (uint8_t v = 0; v < c_voices; v++) c.on(0, v, 0x1000, 0x1000);
    c.reg(100, 0x180, 0);
    const auto tracks = parse(write(c.events, c.options).data);
    ASSERT_EQ(tracks.size(), 25u);
    std::map<std::pair<int, int>, int> seen;
    for (size_t t = 1; t < tracks.size(); t++) {
        int port = -1;
        for (auto& m : tracks[t]) {
            if (m.bytes[0] == 0xff && m.bytes[1] == 0x21) port = m.bytes.at(2);
            if ((m.bytes[0] & 0xf0) != 0x90) continue;
            EXPECT_NE(m.bytes[0] & 15, 9);
            seen[{port, m.bytes[0] & 15}]++;
        }
    }
    EXPECT_EQ(seen.size(), 24u);
}

TEST(SPUMidi, AQuantizerSetsTheTempoAndTheOnsets) {
    struct Fixed final : Quantizer {
        std::vector<Onset> seen;
        Grid grid;
        Grid quantize(const std::vector<Onset>& onsets) override {
            seen = onsets;
            return grid;
        }
    } quantizer;
    Capture c;
    c.options.quantizer = &quantizer;
    c.options.weights[1] = 0.0;
    // 60 beats per minute, then 120.
    c.on(0, 0, 0x1000, 0x1000).on(1020, 1, 0x1000, 0x1000).on(1990, 0, 0x1000, 0x1000).off(2500, 0).off(2500, 1);
    quantizer.grid.beats = {{0.0, 0.0}, {2.0, 2.0}, {2.5, 3.0}};
    quantizer.grid.snapped = {0.0, 1.0, 2.0};
    const auto tracks = parse(write(c.events, c.options).data);
    ASSERT_EQ(quantizer.seen.size(), 3u);
    EXPECT_DOUBLE_EQ(quantizer.seen[1].seconds, 1.02);
    EXPECT_EQ(quantizer.seen[1].voice, 1u);
    EXPECT_EQ(quantizer.seen[1].weight, 0.0);
    std::vector<std::pair<uint32_t, uint32_t>> tempos;
    for (auto& m : tracks[0]) {
        if (m.bytes[1] == 0x51) tempos.push_back({m.tick, m.bytes.at(2) << 16 | m.bytes.at(3) << 8 | m.bytes.at(4)});
    }
    EXPECT_EQ(tempos, (std::vector<std::pair<uint32_t, uint32_t>>{{0, 1000000}, {1920, 500000}}));
    const auto first = notesOf(tracks[1]), second = notesOf(tracks[2]);
    ASSERT_EQ(first.size(), 2u);
    EXPECT_EQ(first[0].end, 1910u);
    EXPECT_EQ(first[1].start, 1920u);
    EXPECT_EQ(first[1].end, 2880u);
    ASSERT_EQ(second.size(), 1u);
    EXPECT_EQ(second[0].start, 960u);
}

TEST(SPUMidi, TimeOnlyMovesForward) {
    Capture c;
    // The cycle count starts over between the two notes.
    c.on(5000, 0, 0x1000, 0x1000).off(5500, 0).on(10, 0, 0x1000, 0x1000).off(260, 0);
    const auto notes = notesOf(parse(write(c.events, c.options).data).at(1));
    ASSERT_EQ(notes.size(), 2u);
    EXPECT_EQ(notes[0].start, 0u);
    EXPECT_EQ(notes[0].end, 960u);
    EXPECT_EQ(notes[1].start, 960u);
    EXPECT_EQ(notes[1].end, 1440u);
}

TEST(SPUMidi, PitchWritesMoveTheEndOfAOneShot) {
    Capture c;
    // Half of it at one pitch, the rest twice as fast. A pitch written past its end plays nothing.
    c.on(0, 0, 0x3000, 0x1000).reg(250, 4, 0x2000).reg(600, 4, 0x1000).off(1000, 0);
    const auto notes = notesOf(parse(write(c.events, c.options).data).at(1));
    ASSERT_EQ(notes.size(), 1u);
    EXPECT_NEAR(notes[0].end, 720, 2);
}

TEST(SPUMidi, TheLastKeyOnOfATickIsTheNote) {
    Capture c;
    c.on(0, 0, 0x1000, 0x1000).on(0, 0, 0x2000, 0x1000).off(100, 0);
    const auto result = write(c.events, c.options);
    EXPECT_EQ(result.notes, 1u);
    const auto notes = notesOf(parse(result.data).at(1));
    ASSERT_EQ(notes.size(), 1u);
    EXPECT_EQ(notes[0].key, 69);
}
