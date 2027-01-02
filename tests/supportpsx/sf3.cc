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

// SF3 banks store each sample as Ogg Vorbis. Both SoundFont readers have to decode them: the
// one in supportpsx/sf2.cc (SPU sample overlays), and TinySoundFont as midi-converter.h
// configures it (midi2psm, midi2spd).

#include <stdint.h>
#include <string.h>

#include <cmath>
#include <numbers>
#include <vector>

#include "gtest/gtest.h"
#include "supportpsx/midi-converter.h"
#include "supportpsx/sf2.h"
#include "tests/supportpsx/sf3-fixture.h"

namespace {

using namespace SF3Fixture;

// Root mean square distance to the sine the fixture was encoded from, relative to its amplitude.
double sineError(const int16_t* pcm, size_t count) {
    double sum = 0.0;
    for (size_t i = 0; i < count; i++) {
        const double ref = std::trunc(c_amplitude * std::sin(2.0 * std::numbers::pi * double(i) / double(c_period)));
        const double d = double(pcm[i]) - ref;
        sum += d * d;
    }
    return std::sqrt(sum / double(count)) / c_amplitude;
}

}  // namespace

static void expectSine(const PCSX::SF2::Sample& s, const char* name) {
    EXPECT_EQ(s.name, name);
    EXPECT_EQ(s.sampleRate, c_rate);
    EXPECT_EQ(s.rootKey, 69);
    ASSERT_EQ(s.pcm.size(), c_points);
    EXPECT_TRUE(s.loops);
    EXPECT_EQ(s.loopStart, c_loopStart);
    EXPECT_EQ(s.loopEnd, c_loopEnd);
    EXPECT_LT(sineError(s.pcm.data(), s.pcm.size()), 0.05);
}

// The region playing `key`, or nullptr.
static const tsf_region* regionFor(const tsf* font, int key) {
    for (int i = 0; i < font->presets[0].regionNum; i++) {
        const tsf_region& r = font->presets[0].regions[i];
        if (key >= r.lokey && key <= r.hikey) return &r;
    }
    return nullptr;
}

static void expectSine(const tsf* font, const tsf_region& r) {
    ASSERT_GE(r.end - r.offset, c_points);
    // tsf's loop_end is inclusive.
    EXPECT_EQ(r.loop_start - r.offset, c_loopStart);
    EXPECT_EQ(r.loop_end - r.offset, c_loopEnd - 1);
    std::vector<int16_t> pcm(c_points);
    for (unsigned i = 0; i < c_points; i++) {
        pcm[i] = int16_t(std::lrint(font->fontSamples[r.offset + i] * 32767.0f));
    }
    EXPECT_LT(sineError(pcm.data(), pcm.size()), 0.05);
}

// The fixture with the byte range of sample `index` moved past the end of smpl.
static std::vector<uint8_t> outOfRangeBank(unsigned index) {
    std::vector<uint8_t> bank(c_bank, c_bank + sizeof(c_bank));
    for (size_t i = 0; i + 8 <= bank.size(); i++) {
        if (memcmp(bank.data() + i, "shdr", 4) != 0) continue;
        uint8_t* h = bank.data() + i + 8 + index * 46;
        const uint32_t start = 0x100000;
        const uint32_t end = start + 0x1000;
        memcpy(h + 20, &start, 4);
        memcpy(h + 24, &end, 4);
        break;
    }
    return bank;
}

TEST(SF3, ReaderDecodesVorbisSamples) {
    const auto samples = PCSX::SF2::read(c_bank, sizeof(c_bank));
    ASSERT_EQ(samples.size(), 2u);
    expectSine(samples[0], "Sine");
    expectSine(samples[1], "Sine2");
}

TEST(SF3, ReaderSkipsOutOfRangeVorbisSamples) {
    const auto bank = outOfRangeBank(1);
    const auto samples = PCSX::SF2::read(bank.data(), bank.size());
    ASSERT_EQ(samples.size(), 1u);
    expectSine(samples[0], "Sine");
}

TEST(SF3, TinySoundFontDecodesVorbisSamples) {
    tsf* font = tsf_load_memory(c_bank, int(sizeof(c_bank)));
    ASSERT_NE(font, nullptr);
    ASSERT_EQ(font->presetNum, 1);
    ASSERT_EQ(font->presets[0].regionNum, 2);
    const tsf_region* low = regionFor(font, 60);
    const tsf_region* high = regionFor(font, 70);
    ASSERT_NE(low, nullptr);
    ASSERT_NE(high, nullptr);
    expectSine(font, *low);
    expectSine(font, *high);
    // The decoded samples are all there is: the Ogg bytes of smpl are not read as PCM after them.
    EXPECT_EQ(high->end - high->offset, c_points);
    // The renderer interpolates one point past a region's end, which tsf keeps at zero.
    EXPECT_EQ(font->fontSamples[high->end], 0.0f);
    tsf_close(font);
}

TEST(SF3, TinySoundFontSkipsOutOfRangeVorbisSamples) {
    // Without bounds checks, tsf reads 1 MiB past smpl here.
    const auto bank = outOfRangeBank(1);
    tsf* font = tsf_load_memory(bank.data(), int(bank.size()));
    ASSERT_NE(font, nullptr);
    const tsf_region* low = regionFor(font, 60);
    const tsf_region* high = regionFor(font, 70);
    ASSERT_NE(low, nullptr);
    ASSERT_NE(high, nullptr);
    expectSine(font, *low);
    EXPECT_EQ(low->end - low->offset, c_points);
    // The rejected sample plays nothing, rather than every sample in the font.
    EXPECT_EQ(high->offset, high->end);
    tsf_close(font);
}

TEST(SF3, TinySoundFontRejectedSampleIgnoresOffsetGenerators) {
    auto bank = outOfRangeBank(1);
    // Turn the second zone's keyRange into startAddrsOffset = -1, pulling its region back into
    // the decoded samples. That zone now covers every key, so read it by position.
    for (size_t i = 0; i + 8 <= bank.size(); i++) {
        if (memcmp(bank.data() + i, "igen", 4) != 0) continue;
        uint8_t* g = bank.data() + i + 8 + 3 * 4;
        ASSERT_EQ(g[0], 43);
        const uint8_t offset[4] = {0, 0, 0xff, 0xff};
        memcpy(g, offset, 4);
        break;
    }
    tsf* font = tsf_load_memory(bank.data(), int(bank.size()));
    ASSERT_NE(font, nullptr);
    ASSERT_EQ(font->presets[0].regionNum, 2);
    const tsf_region& rejected = font->presets[0].regions[1];
    EXPECT_EQ(rejected.offset, rejected.end);
    tsf_close(font);
}

namespace {

std::vector<int16_t> sine(double freq, double rate, size_t count) {
    std::vector<int16_t> pcm(count);
    for (size_t i = 0; i < count; i++) {
        pcm[i] = (int16_t)std::lround(16000.0 * sin(2.0 * std::numbers::pi * freq * i / rate));
    }
    return pcm;
}

double rms(const std::vector<int16_t>& pcm, size_t skip) {
    double sum = 0.0;
    for (size_t i = skip; i < pcm.size() - skip; i++) sum += (double)pcm[i] * pcm[i];
    return sqrt(sum / (pcm.size() - 2 * skip));
}

}  // namespace

// The converters' fit mode halves a sample's rate. A tone well below the new Nyquist has to come
// through at full level, one above it has to be filtered out rather than folded back.
TEST(MidiConverterFit, DecimateKeepsLowBandAndDropsHighBand) {
    auto low = sine(1000.0, 44100.0, 8820);
    auto high = sine(15000.0, 44100.0, 8820);
    auto lowOut = PCSX::MidiConverter::decimatePcm(low, 2);
    auto highOut = PCSX::MidiConverter::decimatePcm(high, 2);
    EXPECT_EQ(lowOut.size(), 4410u);
    EXPECT_EQ(highOut.size(), 4410u);
    EXPECT_NEAR(rms(lowOut, 64) / rms(low, 64), 1.0, 0.02);
    EXPECT_LT(rms(highOut, 64) / rms(high, 64), 0.05);
    EXPECT_EQ(PCSX::MidiConverter::decimatePcm(low, 1), low);
}

namespace {

// SPU ADPCM decoder, enough to read back what encodeSample wrote.
std::vector<int16_t> decodeSpu(const std::vector<uint8_t>& adpcm) {
    static const int pos[5] = {0, 60, 115, 98, 122};
    static const int neg[5] = {0, 0, -52, -55, -60};
    std::vector<int16_t> out;
    int s1 = 0, s2 = 0;
    for (size_t b = 0; b + 16 <= adpcm.size(); b += 16) {
        int shift = adpcm[b] & 0x0f;
        int filter = (adpcm[b] >> 4) & 0x07;
        if (shift > 12) shift = 9;
        if (filter > 4) filter = 4;
        for (int i = 0; i < 28; i++) {
            int nib = (adpcm[b + 2 + i / 2] >> ((i & 1) * 4)) & 0x0f;
            int v = (int16_t)(nib << 12) >> shift;
            v += (s1 * pos[filter] + s2 * neg[filter] + 32) >> 6;
            v = std::clamp(v, -32768, 32767);
            out.push_back((int16_t)v);
            s2 = s1;
            s1 = v;
        }
    }
    return out;
}

// A synthetic one-sample font: tsf only needs fontSamples and the region for extractAndEncode.
struct LoopedFont {
    std::vector<float> data;
    tsf font = {};
    tsf_region region = {};
    LoopedFont(const std::vector<int16_t>& pcm, unsigned ls, unsigned le, unsigned rate = 44100, int rootKey = 60) {
        data.resize(pcm.size() + 1);
        for (size_t i = 0; i < pcm.size(); i++) data[i] = pcm[i] / 32767.0f;
        font.fontSamples = data.data();
        region.loop_mode = TSF_LOOPMODE_CONTINUOUS;
        region.sample_rate = rate;
        region.lokey = 0;
        region.hikey = 127;
        region.hivel = 127;
        region.offset = 0;
        region.end = (unsigned)pcm.size();
        region.loop_start = ls;
        region.loop_end = le - 1;  // inclusive, like tsf
        region.pitch_keycenter = rootKey;
    }
    PCSX::MidiConverter::SampleKey key() const {
        return {region.offset,          region.end,       1,          region.loop_start, region.loop_end,
                region.pitch_keycenter, region.transpose, region.tune};
    }
    PCSX::MidiConverter::SpuSample encode(int factor) {
        std::vector<PCSX::MidiConverter::SpuSample> samples;
        std::map<PCSX::MidiConverter::SampleKey, size_t> sampleMap;
        std::map<PCSX::MidiConverter::SampleKey, int> decimate;
        decimate[key()] = factor;
        uint32_t next = PCSX::MidiConverter::SPU_RAM_BASE;
        PCSX::MidiConverter::extractAndEncode(&font, &region, samples, sampleMap, next,
                                              PCSX::MidiConverter::SPU_RAM_SIZE, false, &decimate);
        return samples.at(0);
    }
};

}  // namespace

// Review finding 1: the loop of a decimated sample is played back to back with itself, so the
// low-pass around its edges must see the loop, not the silence before and after it.
TEST(MidiConverterFit, DecimatedLoopEdgesAreFilteredPeriodically) {
    // 448 samples of silence, a 560-sample loop of ten 56-sample cosine periods (so the loop
    // edges sit at the peak, next to the silence), 200 samples of silence.
    std::vector<int16_t> pcm(448 + 560 + 200, 0);
    for (size_t i = 0; i < 560; i++) {
        pcm[448 + i] = (int16_t)std::lround(16000.0 * cos(2.0 * std::numbers::pi * i / 56.0));
    }
    LoopedFont f(pcm, 448, 448 + 560);
    auto s = f.encode(2);
    ASSERT_TRUE(s.hasLoop);
    auto dec = decodeSpu(s.adpcmData);
    size_t loopStart = s.loopStartByte / 16 * 28;
    ASSERT_EQ(dec.size() - loopStart, 280u);
    double edge = 0.0, middle = 0.0;
    for (size_t j = 0; j < 280; j++) {
        double ideal = 16000.0 * cos(2.0 * std::numbers::pi * j / 28.0);
        double err = fabs(dec[loopStart + j] - ideal);
        // The first loop block comes right after silence, so the encoder cannot predict it and
        // its error is ADPCM quantization, not filtering; leave it out.
        if (j < 28) continue;
        if (j < 70 || j >= 210) {
            edge = std::max(edge, err);
        } else {
            middle = std::max(middle, err);
        }
    }
    EXPECT_LT(edge, 2.0 * middle + 100.0) << "edge error " << edge << ", middle error " << middle;
}

// Review finding 2: decimating a loop must keep its duration, so a single-cycle loop keeps its
// pitch. A 33-sample loop is 16.5 samples at half rate.
TEST(MidiConverterFit, DecimatedLoopKeepsItsPitch) {
    std::vector<int16_t> pcm(112 + 33 + 64);
    for (size_t i = 0; i < pcm.size(); i++) {
        pcm[i] = (int16_t)std::lround(12000.0 * sin(2.0 * std::numbers::pi * i / 33.0));
    }
    for (int factor : {1, 2, 4}) {
        LoopedFont f(pcm, 112, 112 + 33);
        auto s = f.encode(factor);
        ASSERT_TRUE(s.hasLoop);
        // The loop may hold several unrolled cycles: count them on the decoded loop, wrapped.
        auto dec = decodeSpu(s.adpcmData);
        size_t loopStart = s.loopStartByte / 16 * 28;
        size_t loopSamples = dec.size() - loopStart;
        int cycles = 0;
        bool armed = false;
        for (size_t j = 0; j < loopSamples; j++) {
            int v = dec[loopStart + j];
            if (v < -4000) armed = true;
            if (armed && v > 4000) {
                cycles++;
                armed = false;
            }
        }
        double playedRate = s.sampleRate * pow(2.0, s.tune / 1200.0);
        double freqOut = playedRate * cycles / (double)loopSamples;
        double freqIn = 44100.0 / 33.0;
        double cents = 1200.0 * log2(freqOut / freqIn);
        EXPECT_LT(fabs(cents), 1.0) << "factor " << factor << ": loop pitch off by " << cents << " cents";
    }
}

// Review finding 3: a loop that is a single ADPCM block is both the loop start and the loop
// end, so its flags need the start bit and the end bit (0x07), or the voice runs past it.
TEST(MidiConverterFit, SingleBlockLoopHasStartAndEndFlags) {
    std::vector<int16_t> pcm(84);
    for (size_t i = 0; i < pcm.size(); i++) pcm[i] = (int16_t)(1000 * (i % 28));
    PCSX::MidiConverter::SpuSample one, two, three;
    PCSX::MidiConverter::encodeSample(pcm.data(), 28, true, 0, one);
    PCSX::MidiConverter::encodeSample(pcm.data(), 56, true, 28, two);
    PCSX::MidiConverter::encodeSample(pcm.data(), 84, true, 28, three);
    ASSERT_EQ(one.adpcmData.size(), 16u);
    EXPECT_EQ(one.adpcmData[1], 0x07);
    ASSERT_EQ(two.adpcmData.size(), 32u);
    EXPECT_EQ(two.adpcmData[1], 0x00);
    EXPECT_EQ(two.adpcmData[16 + 1], 0x07);
    // A longer loop keeps separate start and end blocks.
    ASSERT_EQ(three.adpcmData.size(), 48u);
    EXPECT_EQ(three.adpcmData[16 + 1], 0x06);
    EXPECT_EQ(three.adpcmData[32 + 1], 0x03);
}

// Review finding 4: a VAB tone folds the sample rate into its center note, so halving the rate
// of a sample with a high root key can push the center past what the center and shift fields
// hold. midi2psm's fit mode must not pick such a sample: the tone would play out of tune.
TEST(MidiConverterFit, VabFitSkipsSamplesWhoseCenterOverflows) {
    std::vector<int16_t> pcm(4096);
    for (size_t i = 0; i < pcm.size(); i++) {
        pcm[i] = (int16_t)std::lround(12000.0 * sin(2.0 * std::numbers::pi * i / 100.0));
    }
    LoopedFont f(pcm, 1024, 2024, 44100, 120);
    auto full = f.encode(1);
    int center, shift;
    // At 44100 Hz the center is the root key itself.
    EXPECT_TRUE(PCSX::MidiConverter::vabCenterShift(full.sampleRate, 120, 0, 0, center, shift));
    EXPECT_EQ(center, 120);

    std::vector<PCSX::MidiConverter::SpuSample> samples = {full};
    std::map<PCSX::MidiConverter::SampleKey, size_t> sampleMap = {{f.key(), 0}};
    std::map<PCSX::MidiConverter::SampleKey, int> decimate;
    PCSX::MidiConverter::SampleKey key;
    int factor = 0;
    double share = 0.0;
    bool picked =
        PCSX::MidiConverter::pickFitCandidate(&f.font, sampleMap, samples, decimate, true, key, factor, share);
    if (picked) {
        // Whatever the fit mode picks has to keep its pitch at the decimated rate.
        auto half = f.encode(factor);
        PCSX::MidiConverter::vabCenterShift(half.sampleRate, 120, 0, half.tune, center, shift);
        double wanted = 120.0 + 12.0 * log2(44100.0 / half.sampleRate) - half.tune / 100.0;
        double cents = (wanted - (center - shift / 100.0)) * 100.0;
        EXPECT_LT(fabs(cents), 1.0) << "factor " << factor << ": center " << center << " shift " << shift << " plays "
                                    << cents << " cents sharp";
    }
    EXPECT_FALSE(picked);
    // The same sample with a low root key can be halved.
    LoopedFont low(pcm, 1024, 2024, 44100, 60);
    samples = {low.encode(1)};
    sampleMap = {{low.key(), 0}};
    EXPECT_TRUE(
        PCSX::MidiConverter::pickFitCandidate(&low.font, sampleMap, samples, decimate, true, key, factor, share));
    EXPECT_EQ(factor, 2);
    // Not if one of its keys plays it 58 semitones lower than the key itself.
    samples[0].keytrackTune = -5800;
    EXPECT_FALSE(
        PCSX::MidiConverter::pickFitCandidate(&low.font, sampleMap, samples, decimate, true, key, factor, share));
}

// Review finding 5: midi2spd uploads the sample body padded to 64 bytes and refuses the song when
// the padded end passes the reverb area, so its fit mode has to keep going until that end fits.
TEST(MidiConverterFit, SpdFitCountsTheUploadPadding) {
    // The hall reverb leaves 479776 bytes; samples ending right there pad to 479824.
    const uint32_t maxSpuAddr = 479776;
    std::vector<PCSX::MidiConverter::SpuSample> samples(2);
    samples[0].adpcmSize = 400000;
    samples[1].adpcmSize = maxSpuAddr - PCSX::MidiConverter::SPU_RAM_BASE - 400000;
    const uint32_t next = PCSX::MidiConverter::SPU_RAM_BASE + samples[0].adpcmSize + samples[1].adpcmSize;
    ASSERT_EQ(next, maxSpuAddr);
    const uint32_t paddedEnd = PCSX::MidiConverter::SPU_RAM_BASE + PCSX::MidiConverter::paddedSampleBytes(samples);
    EXPECT_EQ(paddedEnd, 479824u);
    EXPECT_TRUE(PCSX::MidiConverter::spdSamplesOverflow(samples, next, maxSpuAddr));
    // 16 bytes less pads to exactly the limit, which fits.
    samples[1].adpcmSize -= 16;
    EXPECT_FALSE(PCSX::MidiConverter::spdSamplesOverflow(samples, next - 16, maxSpuAddr));
    EXPECT_TRUE(PCSX::MidiConverter::spdSamplesOverflow(samples, maxSpuAddr + 16, maxSpuAddr));
}

// Second review round: midi2psm's fit check has to judge a halving with the tuning the halved
// sample will store, which carries the loop correction for blocks of 28 * factor samples, not
// the current one. Sweep root keys, tunes and loop lengths around the clamp limit and require
// that a sample is picked exactly when its halved encoding still holds its pitch.
TEST(MidiConverterFit, VabFitJudgesTheHalvedTuning) {
    std::vector<int16_t> pcm(4096);
    for (size_t i = 0; i < pcm.size(); i++) {
        pcm[i] = (int16_t)std::lround(12000.0 * sin(2.0 * std::numbers::pi * i / 31.0));
    }
    int checked = 0, mismatches = 0;
    for (int rootKey = 114; rootKey <= 118; rootKey++) {
        for (int tune = -50; tune <= 0; tune += 2) {
            for (unsigned loopLen = 150; loopLen <= 160; loopLen++) {
                LoopedFont f(pcm, 1024, 1024 + loopLen, 44100, rootKey);
                f.region.tune = tune;
                std::vector<PCSX::MidiConverter::SpuSample> samples = {f.encode(1)};
                std::map<PCSX::MidiConverter::SampleKey, size_t> sampleMap = {{f.key(), 0}};
                std::map<PCSX::MidiConverter::SampleKey, int> decimate;
                PCSX::MidiConverter::SampleKey key;
                int factor = 0, center, shift;
                double share = 0.0;
                bool picked = PCSX::MidiConverter::pickFitCandidate(&f.font, sampleMap, samples, decimate, true, key,
                                                                    factor, share);
                auto half = f.encode(2);
                bool holds = PCSX::MidiConverter::vabCenterShift(half.sampleRate, rootKey, 0, half.tune, center, shift);
                checked++;
                if (picked != holds) {
                    mismatches++;
                    ADD_FAILURE() << "root " << rootKey << " tune " << tune << " loop " << loopLen << ": picked "
                                  << picked << ", halved tune " << half.tune << " holds " << holds;
                }
            }
        }
    }
    EXPECT_EQ(checked, 5 * 26 * 11);
    EXPECT_EQ(mismatches, 0);
}

// Third review round: the fit mode scores a candidate on the PCM that is encoded. A looped sample
// is cut at its loop end and filtered with periodic loop context, so samples after the loop end
// must not move its score, or a harmless tail could steer the fit onto a worse candidate.
TEST(MidiConverterFit, HighBandShareIgnoresThePostLoopTail) {
    std::vector<int16_t> quiet(4096), noisy(4096);
    uint32_t lcg = 12345;
    for (size_t i = 0; i < quiet.size(); i++) {
        int16_t v = (int16_t)std::lround(12000.0 * sin(2.0 * std::numbers::pi * i / 100.0));
        quiet[i] = noisy[i] = v;
        if (i >= 2024) {
            lcg = lcg * 1664525u + 1013904223u;
            quiet[i] = 0;
            noisy[i] = (int16_t)((int)(lcg >> 16) % 20000 - 10000);
        }
    }
    LoopedFont a(quiet, 1024, 2024), b(noisy, 1024, 2024);
    double sa = PCSX::MidiConverter::highBandShare(&a.font, a.key(), 2);
    double sb = PCSX::MidiConverter::highBandShare(&b.font, b.key(), 2);
    EXPECT_LT(sa, 0.001);
    EXPECT_NEAR(sa, sb, 1e-9) << "post-loop tail moved the score from " << sa << " to " << sb;
}

// MidiFile is tested here too: midi-converter.h builds TinySoundFont, so a second file of the tests can only include
// it with TSF_STATIC.

// A format 0 file with the given division, one tempo event of the given value, one note, and the end of the track.
static bool parseMidi(PCSX::MidiConverter::MidiFile& midi, uint16_t division, uint32_t tempo) {
    const uint8_t head[] = {'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 0, 0, 1, uint8_t(division >> 8), uint8_t(division)};
    const uint8_t track[] = {'M', 'T', 'r', 'k', 0, 0, 0, 19};
    const uint8_t setTempo[] = {0, 0xff, 0x51, 3, uint8_t(tempo >> 16), uint8_t(tempo >> 8), uint8_t(tempo)};
    const uint8_t noteAndEnd[] = {0, 0x90, 60, 100, 96, 0x80, 60, 0, 0, 0xff, 0x2f, 0};
    PCSX::IO<PCSX::File> file(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    file->write(head, sizeof(head));
    file->write(track, sizeof(track));
    file->write(setTempo, sizeof(setTempo));
    file->write(noteAndEnd, sizeof(noteAndEnd));
    return midi.parse(file);
}

TEST(MidiFile, TicksPerQuarterNote) {
    PCSX::MidiConverter::MidiFile midi;
    ASSERT_TRUE(parseMidi(midi, 480, 600000));
    EXPECT_EQ(midi.tpqn, 480);
    ASSERT_EQ(midi.events.size(), 4u);
    EXPECT_EQ(midi.events[0].data1, PCSX::MidiConverter::MIDI_META_TEMPO);
    EXPECT_EQ(midi.events[0].tempo, 600000u);
}

TEST(MidiFile, RefusesSmpteDivision) {
    PCSX::MidiConverter::MidiFile midi;
    EXPECT_FALSE(parseMidi(midi, 0xe728, 600000));  // 25 frames per second, 40 ticks per frame
}

TEST(MidiFile, RefusesZeroDivision) {
    PCSX::MidiConverter::MidiFile midi;
    EXPECT_FALSE(parseMidi(midi, 0, 600000));
}

TEST(MidiFile, IgnoresZeroTempo) {
    PCSX::MidiConverter::MidiFile midi;
    ASSERT_TRUE(parseMidi(midi, 480, 0));
    ASSERT_EQ(midi.events.size(), 3u);
    EXPECT_EQ(midi.events[0].type, PCSX::MidiConverter::MIDI_NOTE_ON);
}
