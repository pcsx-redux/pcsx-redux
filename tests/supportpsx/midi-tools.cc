/***************************************************************************
 *   Copyright (C) 2027 PCSX-Redux authors                                 *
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

// midi2psm and midi2spd, run on songs and SoundFonts made here. Each is built into a namespace of
// its own, so everything they include comes first.

#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <numbers>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "args/args.hxx"
#include "fmt/format.h"
#include "gtest/gtest.h"
#include "support/binstruct.h"
#include "support/file.h"
#include "support/tool-args.h"
#include "support/typestring-wrapper.h"
// sf3.cc has the functions of TinySoundFont that the rest of the tests can link to.
#define TSF_STATIC
#include "supportpsx/midi-converter.h"
#include "supportpsx/reverb-presets.h"

#define main toolMain
namespace Midi2Psm {
#include "tools/midi2psm/midi2psm.cc"
}
namespace Midi2Spd {
#include "tools/midi2spd/midi2spd.cc"
}
#undef main

namespace {

typedef std::vector<uint8_t> Bytes;

void put(Bytes& out, const void* data, size_t size) {
    out.insert(out.end(), (const uint8_t*)data, (const uint8_t*)data + size);
}
void put16(Bytes& out, unsigned v) { out.insert(out.end(), {uint8_t(v), uint8_t(v >> 8)}); }
void put32(Bytes& out, uint32_t v) {
    put16(out, v & 0xffff);
    put16(out, v >> 16);
}
void putName(Bytes& out, const char* name) {
    char field[20] = {};
    strncpy(field, name, sizeof(field) - 1);
    put(out, field, sizeof(field));
}
void putChunk(Bytes& out, const char* id, const Bytes& body) {
    put(out, id, 4);
    put32(out, body.size());
    put(out, body.data(), body.size());
    if (body.size() & 1) out.push_back(0);
}
unsigned get16(const Bytes& b, size_t at) { return b.at(at) | (b.at(at + 1) << 8); }
uint32_t get32(const Bytes& b, size_t at) { return get16(b, at) | (get16(b, at + 2) << 16); }

// SoundFont generators.
enum { GEN_KEYRANGE = 43, GEN_ATTENUATION = 48, GEN_TUNE = 52, GEN_SAMPLE = 53, GEN_SCALE = 56, GEN_GROUP = 57 };

struct Zone {
    int lokey, hikey;
    std::map<int, int> generators = {};
};
struct Preset {
    int bank, program;
    std::vector<Zone> zones;
};

// A font of one sample, a sine of 441 Hz (key 69) at 44100 Hz.
Bytes makeFont(const std::vector<Preset>& presets) {
    const unsigned points = 500;
    Bytes smpl, phdr, pbag, pgen, inst, ibag, igen, shdr;
    for (unsigned i = 0; i < points + 46; i++) {
        const double v = i < points ? 12000.0 * std::sin(2.0 * std::numbers::pi * i / 100.0) : 0.0;
        put16(smpl, uint16_t(int16_t(std::lround(v))));
    }
    unsigned instBags = 0, instGens = 0;
    for (size_t p = 0; p <= presets.size(); p++) {
        const bool last = p == presets.size();
        putName(phdr, last ? "EOP" : "preset");
        put16(phdr, last ? 0 : presets[p].program);
        put16(phdr, last ? 0 : presets[p].bank);
        put16(phdr, p);
        for (int i = 0; i < 3; i++) put32(phdr, 0);
        put16(pbag, p);
        put16(pbag, 0);
        putName(inst, last ? "EOI" : "inst");
        put16(inst, instBags);
        if (last) break;
        put16(pgen, 41);  // the instrument
        put16(pgen, p);
        for (auto& zone : presets[p].zones) {
            put16(ibag, instGens);
            put16(ibag, 0);
            instBags++;
            put16(igen, GEN_KEYRANGE);
            put16(igen, zone.lokey | (zone.hikey << 8));
            for (auto& [generator, value] : zone.generators) {
                put16(igen, generator);
                put16(igen, uint16_t(int16_t(value)));
            }
            put16(igen, GEN_SAMPLE);
            put16(igen, 0);
            instGens += 2 + zone.generators.size();
        }
    }
    put16(ibag, instGens);
    put16(ibag, 0);
    put32(pgen, 0);
    put32(igen, 0);
    for (int last = 0; last < 2; last++) {
        putName(shdr, last ? "EOS" : "sine");
        put32(shdr, 0);
        put32(shdr, last ? 0 : points);
        put32(shdr, last ? 0 : 100);
        put32(shdr, last ? 0 : 400);
        put32(shdr, last ? 0 : 44100);
        shdr.push_back(last ? 0 : 69);
        shdr.push_back(0);
        put16(shdr, 0);
        put16(shdr, last ? 0 : 1);
    }
    const Bytes noModulators(10, 0);
    Bytes sdta, pdta, body;
    put(sdta, "sdta", 4);
    putChunk(sdta, "smpl", smpl);
    put(pdta, "pdta", 4);
    putChunk(pdta, "phdr", phdr);
    putChunk(pdta, "pbag", pbag);
    putChunk(pdta, "pmod", noModulators);
    putChunk(pdta, "pgen", pgen);
    putChunk(pdta, "inst", inst);
    putChunk(pdta, "ibag", ibag);
    putChunk(pdta, "imod", noModulators);
    putChunk(pdta, "igen", igen);
    putChunk(pdta, "shdr", shdr);
    put(body, "sfbk", 4);
    putChunk(body, "LIST", sdta);
    putChunk(body, "LIST", pdta);
    Bytes font;
    putChunk(font, "RIFF", body);
    return font;
}

// A song of one track, at 96 ticks per quarter note. Events are in order.
struct Song {
    Bytes track;
    unsigned tick = 0;
    Song& at(unsigned when, std::initializer_list<int> bytes) {
        const unsigned delta = when - tick;
        tick = when;
        if (delta >= 128 * 128) track.push_back(0x80 | (delta >> 14));
        if (delta >= 128) track.push_back(0x80 | (delta >> 7));
        track.push_back(delta & 0x7f);
        for (int b : bytes) track.push_back(uint8_t(b));
        return *this;
    }
    Song& tempo(unsigned when, unsigned bpm) {
        const unsigned us = 60000000 / bpm;
        return at(when, {0xff, 0x51, 3, int(us >> 16), int((us >> 8) & 0xff), int(us & 0xff)});
    }
    Bytes finish(unsigned when) {
        at(when, {0xff, 0x2f, 0});
        Bytes out = {'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 0, 0, 1, 0, 96, 'M', 'T', 'r', 'k'};
        for (int shift = 24; shift >= 0; shift -= 8) out.push_back(uint8_t(track.size() >> shift));
        put(out, track.data(), track.size());
        return out;
    }
};

// Ticks per second of these songs at a tempo, as the files have them.
double rate(unsigned bpm) { return 96.0 * bpm / 60.0; }
double rateOf(uint32_t fixed) { return fixed / 65536.0; }

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        auto* info = testing::UnitTest::GetInstance()->current_test_info();
        path = std::filesystem::temp_directory_path() / (std::string("redux-midi-") + info->name());
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    std::string operator/(const char* name) const { return (path / name).string(); }
    void write(const char* name, const Bytes& data) const {
        std::ofstream((*this) / name, std::ios::binary).write((const char*)data.data(), data.size());
    }
    Bytes read(const char* name) const {
        std::ifstream f((*this) / name, std::ios::binary);
        return Bytes(std::istreambuf_iterator<char>(f), {});
    }
};

template <typename Main>
int run(Main tool, std::vector<std::string> args) {
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    return tool(int(args.size()), argv.data());
}

struct Psm {
    struct Event {
        unsigned tick;
        uint8_t type, channel;
        uint32_t data;
    };
    struct Tone {
        uint8_t vol, center;
        int8_t shift;
        uint8_t min, max;
        int16_t vag;
    };
    int result;
    std::vector<Event> events;
    unsigned programs = 0;
    std::vector<Tone> tones;
    std::vector<unsigned> tonesOfProgram;
    std::vector<Event> ofType(int type) const {
        std::vector<Event> out;
        for (auto& e : events) {
            if (e.type == type) out.push_back(e);
        }
        return out;
    }
    const Tone& toneOf(const Event& noteOn) const {
        return tones.at(((noteOn.data >> 16) & 0xff) * 16 + (noteOn.data >> 24));
    }
};

Psm midi2psm(const Bytes& song, const Bytes& font) {
    TempDir dir;
    dir.write("in.mid", song);
    dir.write("in.sf2", font);
    Psm out;
    out.result = run(Midi2Psm::toolMain,
                     {"midi2psm", dir / "in.mid", "-s", dir / "in.sf2", "-o", dir / "o.psm", "-b", dir / "o.vab"});
    if (out.result != 0) return out;
    const Bytes psm = dir.read("o.psm"), vab = dir.read("o.vab");
    unsigned tick = 0;
    for (uint32_t i = 0; i < get32(psm, 12); i++) {
        const size_t at = 16 + i * 8;
        tick += get16(psm, at);
        const Psm::Event e = {tick, psm[at + 2], psm[at + 3], get32(psm, at + 4)};
        if (e.type == Midi2Psm::PSM_LONG_WAIT) tick += e.data;
        out.events.push_back(e);
    }
    out.programs = get16(vab, 18);
    for (unsigned i = 0; i < out.programs; i++) out.tonesOfProgram.push_back(vab.at(32 + i * 16));
    for (unsigned i = 0; i < out.programs * 16; i++) {
        const size_t at = 32 + 128 * 16 + i * 32;
        out.tones.push_back(
            {vab[at + 2], vab[at + 4], int8_t(vab[at + 5]), vab[at + 6], vab[at + 7], int16_t(get16(vab, at + 22))});
    }
    return out;
}

// What the SPU registers go through when spdplayer plays the file.
struct Spd {
    struct Write {
        unsigned tick;
        unsigned offset, value;
    };
    struct Rate {
        unsigned tick;
        uint32_t rate;
    };
    struct Key {
        unsigned tick, voice;
        uint32_t rate;
        unsigned volL, volR, pitch, start, adsrLo, adsrHi;
    };
    int result;
    unsigned macros = 0;
    std::vector<Key> keyOns;
    std::vector<std::pair<unsigned, unsigned>> keyOffs;  // tick, voice
    std::vector<unsigned> ends;                          // the tick of each end of the song
};

Spd midi2spd(const Bytes& song, const Bytes& font, unsigned rounds = 1, const char* voices = "16") {
    TempDir dir;
    dir.write("in.mid", song);
    dir.write("in.sf2", font);
    Spd out;
    out.result = run(Midi2Spd::toolMain, {"midi2spd", dir / "in.mid", "-s", dir / "in.sf2", "-o", dir / "o.spd", "-r",
                                          "off", "-v", voices});
    if (out.result != 0) return out;
    const Bytes spd = dir.read("o.spd");
    std::map<unsigned, std::vector<uint32_t>> macros;
    std::map<unsigned, unsigned> regs;
    unsigned tick = 0;
    uint32_t tickRate = 0;
    size_t loop = 0;
    const auto write = [&](unsigned offset, unsigned value) {
        const unsigned high = (offset & 2) ? 16 : 0;
        for (unsigned v = 0; v < 16; v++) {
            if (!((value >> v) & 1)) continue;
            const unsigned voice = v + high, r = voice * 16;
            if (offset == 0x188 || offset == 0x18a) {
                out.keyOns.push_back(
                    {tick, voice, tickRate, regs[r], regs[r + 2], regs[r + 4], regs[r + 6], regs[r + 8], regs[r + 10]});
            } else if (offset == 0x18c || offset == 0x18e) {
                out.keyOffs.push_back({tick, voice});
            }
        }
        regs[offset] = value;
    };
    for (size_t at = 16; at < spd.size();) {
        const uint32_t header = get32(spd, at), type = header >> 24, words = header & 0xffffff;
        const size_t payload = at + 4;
        at = payload + words * 4;
        if (type == 0x13) {
            // spdplayer has room for 256.
            const uint32_t index = get32(spd, payload);
            out.macros++;
            if (index >= 256) continue;
            for (uint32_t i = 1; i < words; i++) macros[index].push_back(get32(spd, payload + i * 4));
        } else if (type == 0x30) {
            tickRate = get32(spd, payload);
        } else if (type == 0x03) {
            loop = at;
        } else if (type == 0x02) {
            out.ends.push_back(tick);
            if (out.ends.size() == rounds) break;
            at = loop;
        } else if (type == 0x00) {
            for (uint32_t i = 0; i < words; i++) {
                const uint32_t word = get32(spd, payload + i * 4);
                const unsigned offset = word >> 16, value = word & 0xffff;
                if (offset == 0xefff) {
                    tick += value;
                } else if (offset >= 0xf000) {
                    for (uint32_t w : macros[offset & 0xfff]) write((w >> 16) + value * 16, w & 0xffff);
                } else {
                    write(offset, value);
                }
            }
        }
    }
    return out;
}

const Preset c_plain = {0, 0, {{0, 127}}};

}  // namespace

// 40% of 500 centibels are 20 dB: a tenth of the volume.
TEST(MidiTools, Attenuation) {
    const Bytes font = makeFont({{0, 0, {{0, 69}, {70, 127, {{GEN_ATTENUATION, 500}}}}}});
    const Bytes song = Song().at(0, {0xb0, 7, 127}).at(0, {0x90, 69, 127}).at(0, {0x90, 70, 127}).finish(96);
    const auto psm = midi2psm(song, font);
    ASSERT_EQ(psm.result, 0);
    const auto notes = psm.ofType(Midi2Psm::PSM_NOTE_ON);
    ASSERT_EQ(notes.size(), 2u);
    EXPECT_EQ(psm.toneOf(notes[0]).vol, 127);
    EXPECT_EQ(psm.toneOf(notes[1]).vol, 13);
    const auto spd = midi2spd(song, font);
    ASSERT_EQ(spd.keyOns.size(), 2u);
    EXPECT_EQ(spd.keyOns[0].volL, 0x3fffu);
    // The volume has 127 steps before the pan.
    EXPECT_NEAR(double(spd.keyOns[1].volL) / 0x3fff, 0.1, 1.0 / 127);
}

// A program of a VAB has 16 tones. A preset with more regions goes on in the next one.
TEST(MidiTools, MoreRegionsThanTonesInAProgram) {
    Preset preset = {0, 0, {}};
    Song song;
    for (int i = 0; i < 40; i++) {
        preset.zones.push_back({40 + i, 40 + i, {{GEN_TUNE, i}}});
        song.at(i * 2, {0x90, 40 + i, 100}).at(i * 2 + 1, {0x80, 40 + i, 0});
    }
    // And once more, on the tones that are there.
    song.at(100, {0x90, 40, 100}).at(101, {0x80, 40, 0}).at(102, {0x90, 79, 100}).at(103, {0x80, 79, 0});
    const auto psm = midi2psm(song.finish(104), makeFont({preset}));
    ASSERT_EQ(psm.result, 0);
    EXPECT_EQ(psm.programs, 3u);
    EXPECT_EQ(psm.tonesOfProgram, (std::vector<unsigned>{16, 16, 8}));
    const auto notes = psm.ofType(Midi2Psm::PSM_NOTE_ON);
    ASSERT_EQ(notes.size(), 42u);
    for (auto& e : notes) {
        const auto& tone = psm.toneOf(e);
        EXPECT_EQ(tone.min, e.data & 0xff);
        EXPECT_EQ(tone.max, e.data & 0xff);
    }
}

// The player holds the addresses of 254 samples.
TEST(MidiTools, MoreSamplesThanAVabHolds) {
    std::vector<Preset> presets;
    Song song;
    for (int p = 0; p < 2; p++) {
        Preset preset = {0, p, {}};
        song.at(song.tick, {0xc0, p});
        for (int key = 0; key < 128; key++) {
            preset.zones.push_back({key, key, {{GEN_TUNE, p * 50 + key % 50}, {51, key / 50}}});
            song.at(song.tick, {0x90, key, 100}).at(song.tick + 1, {0x80, key, 0});
        }
        presets.push_back(preset);
    }
    EXPECT_NE(midi2psm(song.finish(300), makeFont(presets)).result, 0);
}

// With a scale tuning of 0, every key plays the sample as it is. A VAB has nothing like it.
TEST(MidiTools, ScaleTuning) {
    const Bytes font = makeFont({{0, 0, {{0, 127, {{GEN_SCALE, 0}}}}}, {0, 1, {{0, 127, {{GEN_SCALE, 50}}}}}});
    const Bytes song = Song()
                           .at(0, {0x90, 69, 100})
                           .at(0, {0x90, 57, 100})
                           .at(0, {0xc0, 1})
                           .at(0, {0x90, 45, 100})
                           .at(0, {0x90, 79, 100})
                           .finish(96);
    const double expected[] = {0, 0, -1200, 500};
    const auto psm = midi2psm(song, font);
    const auto notes = psm.ofType(Midi2Psm::PSM_NOTE_ON);
    ASSERT_EQ(notes.size(), 4u);
    const auto spd = midi2spd(song, font);
    ASSERT_EQ(spd.keyOns.size(), 4u);
    // The loop is rebuilt on whole blocks, which the first note shows the pitch of.
    for (int i = 0; i < 4; i++) {
        const auto& tone = psm.toneOf(notes[i]);
        const auto& first = psm.toneOf(notes[0]);
        const double cents = (int(notes[i].data & 0xff) - tone.center) * 100.0 + tone.shift;
        const double base = (69 - first.center) * 100.0 + first.shift;
        EXPECT_NEAR(cents - base, expected[i], 1.0) << "note " << i;
        EXPECT_NEAR(1200.0 * std::log2(double(spd.keyOns[i].pitch) / spd.keyOns[0].pitch), expected[i], 2.0);
    }
}

// A pitch that is too low for its key doesn't fit in a tone: two semitones under the sample at key 127 would take
// center note 129.
TEST(MidiTools, WarnsAboutPitchesAVabCannotHold) {
    const Bytes font = makeFont({{0, 0, {{0, 127, {{GEN_SCALE, 0}, {51, -2}}}}}});
    for (int key : {100, 127}) {
        testing::internal::CaptureStderr();
        const auto psm = midi2psm(Song().at(0, {0x90, key, 100}).finish(96), font);
        const std::string errors = testing::internal::GetCapturedStderr();
        EXPECT_EQ(psm.result, 0);
        EXPECT_EQ(errors.find("out of tune") != std::string::npos, key == 127) << errors;
    }
}

// The end of the track is the end of the song, and a rest before it is part of it.
TEST(MidiTools, RestAtTheEnd) {
    const Bytes font = makeFont({c_plain});
    const Bytes song = Song().at(0, {0x90, 60, 100}).at(96, {0x80, 60, 0}).finish(384);
    const auto psm = midi2psm(song, font);
    ASSERT_FALSE(psm.events.empty());
    EXPECT_EQ(psm.events.back().type, Midi2Psm::PSM_END);
    EXPECT_EQ(psm.events.back().tick, 384u);
    EXPECT_EQ(midi2spd(song, font, 2).ends, (std::vector<unsigned>{384, 768}));
}

// The player goes back to the loop point with the tempo of the end of the song.
TEST(MidiTools, TempoAfterTheLoop) {
    const Bytes font = makeFont({c_plain});
    for (bool marker : {false, true}) {
        Song song;
        song.tempo(0, 60);
        if (marker) song.at(96, {0xb0, 111, 0});
        song.at(96, {0x90, 60, 100}).at(192, {0x80, 60, 0}).tempo(192, 240).at(200, {0xb0, 1, 0});
        const Bytes file = song.finish(288);
        const auto psm = midi2psm(file, font);
        double tickRate = 0;
        bool looped = false;
        for (auto& e : psm.events) {
            if (e.type == Midi2Psm::PSM_LOOP_POINT) looped = true;
            if (looped && e.type == Midi2Psm::PSM_TEMPO_CHANGE) tickRate = rateOf(e.data);
            if (looped && e.type == Midi2Psm::PSM_NOTE_ON) break;
        }
        EXPECT_NEAR(tickRate, rate(60), 0.01) << "marker " << marker;
        const auto spd = midi2spd(file, font, 2);
        ASSERT_EQ(spd.keyOns.size(), 2u);
        EXPECT_NEAR(rateOf(spd.keyOns[0].rate), rate(60), 0.01);
        EXPECT_NEAR(rateOf(spd.keyOns[1].rate), rate(60), 0.01) << "marker " << marker;
    }
}

// midi2spd leaves out the writes of values that a register has already. Back at the loop point, it
// has those of the end of the song.
TEST(MidiTools, RegistersAfterTheLoop) {
    const Bytes font = makeFont({c_plain, {0, 1, {{0, 127, {{GEN_TUNE, 30}}}}}});
    const Bytes song = Song()
                           .at(0, {0x90, 60, 100})
                           .at(48, {0x80, 60, 0})
                           .at(96, {0xb0, 111, 0})
                           .at(96, {0x90, 60, 100})
                           .at(144, {0x80, 60, 0})
                           .at(144, {0xc0, 1})
                           .at(192, {0x90, 72, 40})
                           .at(240, {0x80, 72, 0})
                           .finish(288);
    const auto spd = midi2spd(song, font, 2);
    ASSERT_EQ(spd.keyOns.size(), 5u);
    const auto &before = spd.keyOns[1], &after = spd.keyOns[3];
    EXPECT_EQ(after.tick, 288u);
    EXPECT_EQ(after.voice, before.voice);
    EXPECT_EQ(after.start, before.start);
    EXPECT_EQ(after.pitch, before.pitch);
    EXPECT_EQ(after.volL, before.volL);
    EXPECT_EQ(after.volR, before.volR);
}

// The same for the controllers, which psmplayer keeps.
TEST(MidiTools, ControllersAfterTheLoop) {
    const Bytes song = Song()
                           .at(0, {0xb0, 7, 90})
                           .at(0, {0xb0, 10, 20})
                           .at(96, {0xb0, 111, 0})
                           .at(96, {0x90, 60, 100})
                           .at(120, {0xb0, 7, 10})
                           .at(130, {0xe0, 0, 0x70})
                           .at(140, {0xb0, 64, 127})
                           .at(144, {0x80, 60, 0})
                           .finish(192);
    const auto psm = midi2psm(song, makeFont({c_plain}));
    std::map<int, uint32_t> state;
    bool looped = false;
    for (auto& e : psm.events) {
        if (looped && e.type == Midi2Psm::PSM_NOTE_ON) break;
        if (looped) state[e.type] = e.data;
        if (e.type == Midi2Psm::PSM_LOOP_POINT) looped = true;
    }
    ASSERT_TRUE(looped);
    EXPECT_EQ(state.count(Midi2Psm::PSM_CC_VOLUME), 1u);
    EXPECT_EQ(state[Midi2Psm::PSM_CC_VOLUME], 90u);
    EXPECT_EQ(state.count(Midi2Psm::PSM_PITCH_BEND), 1u);
    EXPECT_EQ(state[Midi2Psm::PSM_PITCH_BEND], 0u);
    EXPECT_EQ(state.count(Midi2Psm::PSM_CC_SUSTAIN), 1u);
    EXPECT_EQ(state[Midi2Psm::PSM_CC_SUSTAIN], 0u);
    // The pan is the same all along.
    EXPECT_EQ(state.count(Midi2Psm::PSM_CC_PAN), 0u);
}

// A note without an end stops with the song, rather than sound on through the next round.
TEST(MidiTools, NoteThatNeverEnds) {
    const Bytes font = makeFont({c_plain});
    const Bytes song = Song().at(48, {0x90, 60, 100}).finish(192);
    const auto offs = midi2psm(song, font).ofType(Midi2Psm::PSM_NOTE_OFF);
    ASSERT_EQ(offs.size(), 1u);
    EXPECT_EQ(offs[0].tick, 192u);
    const auto spd = midi2spd(song, font);
    ASSERT_EQ(spd.keyOffs.size(), 1u);
    EXPECT_EQ(spd.keyOffs[0], (std::pair<unsigned, unsigned>{192, 0}));
}

// The key offs of a tick come before its key ons, so a note of no length would never stop.
TEST(MidiTools, NoteOfNoLength) {
    const Bytes song = Song()
                           .at(48, {0x90, 60, 100})
                           .at(48, {0x80, 60, 0})
                           .at(96, {0x90, 64, 100})
                           .at(144, {0x80, 64, 0})
                           .at(144, {0x90, 65, 100})
                           .finish(192);
    const auto spd = midi2spd(song, makeFont({c_plain}));
    ASSERT_EQ(spd.keyOns.size(), 2u);
    EXPECT_EQ(spd.keyOns[0].tick, 96u);
    // The voice that the first note leaves takes the second one in the same tick.
    EXPECT_EQ(spd.keyOns[1].tick, 144u);
}

// "Reset All Controllers" leaves the volume, the pan and the reverb (RP-015), and lets go of the
// notes that the pedal holds.
TEST(MidiTools, ResetAllControllers) {
    const Bytes font = makeFont({c_plain});
    const Bytes song = Song()
                           .at(0, {0xb0, 7, 50})
                           .at(0, {0xb0, 10, 0})
                           .at(0, {0xb0, 64, 127})
                           .at(0, {0x90, 60, 100})
                           .at(48, {0x80, 60, 0})
                           .at(96, {0xb0, 121, 0})
                           .at(144, {0x90, 60, 100})
                           .finish(192);
    const auto spd = midi2spd(song, font);
    ASSERT_EQ(spd.keyOns.size(), 2u);
    EXPECT_EQ(spd.keyOns[0].volR, 0u);
    EXPECT_EQ(spd.keyOns[1].volR, 0u);
    EXPECT_EQ(spd.keyOns[1].volL, spd.keyOns[0].volL);
    ASSERT_FALSE(spd.keyOffs.empty());
    EXPECT_EQ(spd.keyOffs[0].first, 96u);
    const auto psm = midi2psm(song, font);
    ASSERT_EQ(psm.result, 0);
    for (auto& e : psm.events) {
        if (e.tick != 96) continue;
        EXPECT_NE(e.type, Midi2Psm::PSM_CC_VOLUME);
        EXPECT_NE(e.type, Midi2Psm::PSM_CC_PAN);
        EXPECT_NE(e.type, Midi2Psm::PSM_CC_REVERB);
    }
}

// An exclusive class ends the other notes of its preset, not those of another one.
TEST(MidiTools, ExclusiveClassIsOfAPreset) {
    const Zone zone = {0, 127, {{GEN_GROUP, 1}}};
    const Bytes font = makeFont({{0, 0, {zone}}, {0, 1, {zone}}});
    const Bytes song =
        Song().at(0, {0xc1, 1}).at(0, {0x90, 60, 100}).at(48, {0x91, 64, 100}).at(96, {0x90, 67, 100}).finish(192);
    const auto spd = midi2spd(song, font);
    ASSERT_EQ(spd.keyOns.size(), 3u);
    EXPECT_EQ(spd.keyOns[1].voice, 1u);
    for (auto& [tick, voice] : spd.keyOffs) EXPECT_EQ(tick, 192u) << "voice " << voice;
}

// spdplayer has room for 256 macros, and ignores the others: notes past them still need a sample.
TEST(MidiTools, MoreMacrosThanThePlayerHolds) {
    std::vector<Preset> presets;
    Song song;
    for (int p = 0; p < 3; p++) {
        Preset preset = {0, p, {}};
        song.at(song.tick, {0xc0, p});
        for (int key = 0; key < 100; key++) {
            // Each has a tuning of its own, and with it a sample of its own.
            preset.zones.push_back({key, key, {{GEN_TUNE, p * 30 + key % 30}, {51, key / 30}}});
            song.at(song.tick, {0x90, key, 100}).at(song.tick + 1, {0x80, key, 0});
        }
        presets.push_back(preset);
    }
    const auto spd = midi2spd(song.finish(400), makeFont(presets));
    ASSERT_EQ(spd.result, 0);
    EXPECT_EQ(spd.macros, 256u);
    ASSERT_EQ(spd.keyOns.size(), 300u);
    std::set<unsigned> starts;
    for (auto& k : spd.keyOns) starts.insert(k.start);
    EXPECT_EQ(starts.size(), 300u);
}
