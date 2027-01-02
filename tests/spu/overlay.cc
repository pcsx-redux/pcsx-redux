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

#include "spu/overlay.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "gtest/gtest.h"
#include "spu/samplepitch.h"
#include "supportpsx/adpcm.h"
#include "supportpsx/rootkey.h"
#include "supportpsx/sf2.h"
#include "supportpsx/spusample.h"

namespace {

// A bank with a record, at note 60, for every sample named like a signature.
std::shared_ptr<const PCSX::SPU::Overlay> pack(std::vector<PCSX::SF2::Sample> samples, unsigned* skipped = nullptr) {
    std::string comment;
    for (auto& s : samples) {
        if (s.name.size() == 16) comment += "spu-sample " + s.name + " 16 60\n";
    }
    auto data = PCSX::SF2::write(samples, "pack", comment);
    return PCSX::SPU::Overlay::fromSF2(data.data(), data.size(), skipped);
}

PCSX::SF2::Sample ramp(const char* name, int count) {
    PCSX::SF2::Sample s;
    s.name = name;
    for (int i = 0; i < count; i++) s.pcm.push_back(int16_t(i * 100));
    return s;
}

}  // namespace

TEST(SPUOverlay, KeysOnSignatureNames) {
    unsigned skipped = 0;
    auto overlay =
        pack({ramp("00000000000000ff", 10), ramp("not a signature", 10), ramp("ABCDEF0123456789", 10)}, &skipped);
    ASSERT_NE(overlay, nullptr);
    EXPECT_EQ(overlay->size(), 2u);
    EXPECT_EQ(skipped, 1u);
    EXPECT_NE(overlay->find(0xff, 16), nullptr);
    EXPECT_NE(overlay->find(0xabcdef0123456789, 16), nullptr);
    EXPECT_EQ(overlay->find(0xfe, 16), nullptr);
}

TEST(SPUOverlay, MatchesTheRecordedSizeToo) {
    std::vector<PCSX::SF2::Sample> samples{ramp("00000000000000ff", 10)};
    auto data = PCSX::SF2::write(samples, "pack", "spu-sample 00000000000000ff 32 60\n");
    auto overlay = PCSX::SPU::Overlay::fromSF2(data.data(), data.size());
    ASSERT_NE(overlay, nullptr);
    EXPECT_NE(overlay->find(0xff, 32), nullptr);
    EXPECT_EQ(overlay->find(0xff, 16), nullptr);
    EXPECT_EQ(overlay->find(0xff, 48), nullptr);
}

TEST(SPUOverlay, RateAndRootKeyScaleThePitch) {
    // At pitch 1000h a 44100 Hz sample on note 60 advances one sample per output sample.
    // Half the rate, or a root key an octave up, halves it.
    auto a = ramp("0000000000000001", 100);
    auto b = ramp("0000000000000002", 100);
    b.sampleRate = 22050;
    auto c = ramp("0000000000000003", 100);
    c.rootKey = 72;
    auto overlay = pack({a, b, c});
    ASSERT_NE(overlay, nullptr);
    const int32_t unity = 0x10000;
    for (uint64_t sig : {1, 2, 3}) {
        PCSX::SPU::OverlayVoice voice;
        voice.start(overlay, overlay->find(sig, 16));
        std::vector<int32_t> out;
        for (int i = 0; i < 4; i++) out.push_back(voice.next(unity));
        if (sig == 1) {
            EXPECT_EQ(out, (std::vector<int32_t>{0, 100, 200, 300}));
        } else {
            EXPECT_EQ(out, (std::vector<int32_t>{0, 50, 100, 150})) << "signature " << sig;
        }
    }
    // A positive pitch correction raises the pitch: +100 cents is one semitone up.
    auto d = ramp("0000000000000004", 100);
    d.rootKey = 72;
    d.correction = 100;
    auto corrected = pack({d});
    PCSX::SPU::OverlayVoice up;
    up.start(corrected, corrected->find(4, 16));
    up.next(unity);
    EXPECT_NEAR(up.next(unity), 100 * 0.5 * std::exp2(100.0 / 1200.0), 1);

    // Twice the pitch, twice the speed.
    PCSX::SPU::OverlayVoice voice;
    voice.start(overlay, overlay->find(1, 16));
    voice.next(unity * 2);
    EXPECT_EQ(voice.next(unity * 2), 200);
}

TEST(SPUOverlay, OneShotEndsInSilenceAndStaysActive) {
    auto overlay = pack({ramp("0000000000000001", 3)});
    PCSX::SPU::OverlayVoice voice;
    voice.start(overlay, overlay->find(1, 16));
    EXPECT_EQ(voice.next(0x10000), 0);
    EXPECT_EQ(voice.next(0x10000), 100);
    EXPECT_EQ(voice.next(0x10000), 200);
    // The original sample must not come back through: the voice stays overlaid, silent.
    EXPECT_EQ(voice.next(0x10000), 0);
    EXPECT_TRUE(voice.active());
    voice.reset();
    EXPECT_FALSE(voice.active());
}

TEST(SPUOverlay, LoopWraps) {
    auto s = ramp("0000000000000001", 6);
    s.loops = true;
    s.loopStart = 2;
    s.loopEnd = 6;
    auto overlay = pack({s});
    PCSX::SPU::OverlayVoice voice;
    voice.start(overlay, overlay->find(1, 16));
    std::vector<int32_t> out;
    for (int i = 0; i < 12; i++) out.push_back(voice.next(0x10000));
    EXPECT_EQ(out, (std::vector<int32_t>{0, 100, 200, 300, 400, 500, 200, 300, 400, 500, 200, 300}));
}

// The sample before the last step, also when that step went over the end of the loop for the first time.
TEST(SPUOverlay, TheValueBeforeALoop) {
    auto s = ramp("0000000000000001", 12);
    s.loops = true;
    s.loopStart = 10;
    s.loopEnd = 11;
    auto overlay = pack({s});
    PCSX::SPU::OverlayVoice voice;
    voice.start(overlay, overlay->find(1, 16));
    for (const int value : {0, 300, 600, 900, 1000, 1000}) {
        EXPECT_EQ(voice.next(0x30000), value);
        EXPECT_EQ(voice.valueBefore(0x30000), value);
    }
}

// A pitch written shortly after the voice's turn takes back the step it had made with the old one.
TEST(SPUOverlay, StepsAreTakenBack) {
    auto once = pack({ramp("0000000000000001", 4)});
    PCSX::SPU::OverlayVoice voice;
    voice.start(once, once->find(1, 16));
    for (int i = 0; i < 4; i++) EXPECT_EQ(voice.next(0x10000), i * 100);
    voice.advance(-0x10000);
    EXPECT_EQ(voice.next(0), 300);
    // After it has ended too, by as much as it went on since.
    for (int i = 0; i < 3; i++) voice.next(0x10000);
    EXPECT_EQ(voice.next(0), 0);
    voice.advance(-0x20000);
    EXPECT_EQ(voice.next(0), 0);
    voice.advance(-0x10000);
    EXPECT_EQ(voice.next(0), 300);

    auto s = ramp("0000000000000001", 6);
    s.loops = true;
    s.loopStart = 2;
    s.loopEnd = 6;
    auto loop = pack({s});
    voice.start(loop, loop->find(1, 16));
    for (int i = 0; i < 2; i++) voice.next(0x10000);
    // In the part before the loop it is only the way back.
    voice.advance(-0x10000);
    EXPECT_EQ(voice.next(0x10000), 100);
    for (int i = 2; i < 6; i++) EXPECT_EQ(voice.next(0x10000), i * 100);
    voice.advance(-0x10000);
    EXPECT_EQ(voice.next(0), 500);

    // A loop from the start on, and one shorter than the step.
    s.loopStart = 0;
    loop = pack({s});
    voice.start(loop, loop->find(1, 16));
    for (int i = 0; i < 6; i++) voice.next(0x10000);
    voice.advance(-0x10000);
    EXPECT_EQ(voice.next(0), 500);
    s.loopStart = 4;
    s.loopEnd = 5;
    loop = pack({s});
    voice.start(loop, loop->find(1, 16));
    for (int i = 0; i < 8; i++) voice.next(0x10000);
    voice.advance(-0x38000);
    EXPECT_EQ(voice.next(0), 400);
}

TEST(SPUOverlay, ReplacementIsTunedAgainstTheOriginal) {
    // An exported sample comes back with the root key and correction the export measured, and
    // the original measures the same note, so it plays unchanged: 300 Hz is note 62.37,
    // written as key 62 with -37 cents. Tuned against note 60 it would play at 0.87.
    auto exported = ramp("0000000000000001", 100);
    const auto measured = PCSX::RootKey::fromFundamental(300.0);
    exported.rootKey = measured.key;
    exported.correction = measured.correction;
    auto overlay = pack({exported});
    PCSX::SPU::OverlayVoice same;
    same.start(overlay, overlay->find(1, 16), measured.note);
    same.next(0x10000);
    EXPECT_NEAR(same.next(0x10000), 100, 1);

    // A replacement on A4 standing in for an original that sounds A3 plays an octave down.
    auto a4 = ramp("0000000000000002", 100);
    a4.rootKey = 69;
    overlay = pack({a4});
    PCSX::SPU::OverlayVoice down;
    down.start(overlay, overlay->find(2, 16), 57.0);
    down.next(0x10000);
    EXPECT_EQ(down.next(0x10000), 50);
}

TEST(SPUSamplePitch, LoopDecodeKeepsTheFilterHistory) {
    // Block 0 is the attack, blocks 1-2 loop. Filter 1 feeds each block the previous one's
    // last samples, so the second pass round the loop differs from the first.
    using namespace PCSX::SPUSample;
    std::vector<uint8_t> ram(c_ramSize);
    const uint32_t start = 0x1000;
    for (unsigned b = 0; b < 3; b++) {
        uint8_t* block = ram.data() + start + b * c_blockSize;
        block[0] = 0x14;  // filter 1, shift 4
        for (unsigned i = 2; i < c_blockSize; i++) block[i] = uint8_t(0x11 * (b + i));
    }
    ram[start + 1 * c_blockSize + 1] = c_flagLoopStart;
    ram[start + 2 * c_blockSize + 1] = c_flagLoopEnd | c_flagRepeat;
    const auto extent = walk(ram.data(), start);
    ASSERT_TRUE(extent.repeats && extent.hasLoop);

    const auto pcm = PCSX::SPU::decodeSample(ram.data(), extent, 200);
    ASSERT_GE(pcm.size(), 200u);
    EXPECT_EQ(pcm.size() % c_samplesPerBlock, 0u);

    // Reference: one decoder walking blocks 0, 1, 2, 1, 2, ...
    std::array<int32_t, 2> history = {};
    std::vector<int16_t> expected;
    for (unsigned b = 0; expected.size() < pcm.size(); b = b == 2 ? 1 : b + 1) {
        int16_t samples[c_samplesPerBlock];
        PCSX::ADPCM::Decoder::decodeSPUSamples(ram.data() + start + b * c_blockSize, history, samples);
        expected.insert(expected.end(), std::begin(samples), std::end(samples));
    }
    EXPECT_EQ(pcm, expected);

    // And the loop's second pass is not a copy of its first.
    const size_t loopStart = c_samplesPerBlock, loopLength = 2 * c_samplesPerBlock;
    EXPECT_NE(std::vector<int16_t>(pcm.begin() + loopStart, pcm.begin() + loopStart + loopLength),
              std::vector<int16_t>(pcm.begin() + loopStart + loopLength, pcm.begin() + loopStart + 2 * loopLength));

    // Without a minimum, one pass.
    EXPECT_EQ(PCSX::SPU::decodeSample(ram.data(), extent).size(), 3 * c_samplesPerBlock);
}

TEST(SPUOverlay, ReadsTheRecords) {
    std::vector<PCSX::SF2::Sample> samples = {ramp("00000000000000ff", 10), ramp("00000000000000fe", 10)};
    auto data = PCSX::SF2::write(samples, "pack",
                                 "prose\nspu-sample 00000000000000ff 48 57.25\nspu-sample 0000000000000001 64 60\n");
    unsigned skipped = 0;
    auto overlay = PCSX::SPU::Overlay::fromSF2(data.data(), data.size(), &skipped);
    ASSERT_NE(overlay, nullptr);
    ASSERT_NE(overlay->find(0xff, 48), nullptr);
    EXPECT_DOUBLE_EQ(overlay->find(0xff, 48)->originalNote, 57.25);
    // A sample with no record is not a replacement.
    EXPECT_EQ(overlay->find(0xfe, 16), nullptr);
    EXPECT_EQ(skipped, 1u);
    EXPECT_EQ(overlay->size(), 1u);
}

TEST(SPUOverlay, RecordedSizesFilterKeyOns) {
    std::vector<PCSX::SF2::Sample> samples = {ramp("00000000000000ff", 10), ramp("00000000000000fe", 10)};
    auto data = PCSX::SF2::write(
        samples, "pack",
        "spu-sample 00000000000000ff 48 57.25\nspu-sample 00000000000000fe 4096 60\nspu-sample 0000000000000001 64 60");
    auto overlay = PCSX::SPU::Overlay::fromSF2(data.data(), data.size());
    ASSERT_NE(overlay, nullptr);
    EXPECT_TRUE(overlay->mayReplace(48));
    EXPECT_TRUE(overlay->mayReplace(4096));
    EXPECT_FALSE(overlay->mayReplace(16));
    // A record with no replacement does not count.
    EXPECT_FALSE(overlay->mayReplace(64));
}

// Listening to a replacement plays it at the note the original has at pitch 1000h, as the voices do.
TEST(SPUOverlay, PreviewRateMatchesTheVoice) {
    auto a = ramp("0000000000000001", 100);
    a.sampleRate = 22050;
    a.rootKey = 67;
    auto overlay = pack({a});
    ASSERT_NE(overlay, nullptr);
    PCSX::SPU::Overlay::Entry entry = *overlay->find(1, 16);
    EXPECT_NEAR(entry.previewRate(), 22050 * std::exp2(-7.0 / 12.0), 0.01);
    entry.originalNote = 72.0;
    EXPECT_NEAR(entry.previewRate(), 22050 * std::exp2(5.0 / 12.0), 0.01);
    EXPECT_EQ(entry.soundRate(), 29433u);
}

// At another rate it would play at another pitch.
TEST(SPUOverlay, NoPreviewAtARateTheOutputCannotPlay) {
    auto a = ramp("0000000000000001", 100);
    a.sampleRate = 44100;
    a.rootKey = 36;
    auto overlay = pack({a});
    ASSERT_NE(overlay, nullptr);
    PCSX::SPU::Overlay::Entry entry = *overlay->find(1, 16);
    entry.originalNote = 72.0;
    EXPECT_EQ(entry.soundRate(), 352800u);
    entry.originalNote = 84.0;
    EXPECT_EQ(entry.soundRate(), std::nullopt);
    entry.originalNote = -200.0;
    EXPECT_EQ(entry.soundRate(), std::nullopt);
}

TEST(SPUSamplePitch, SilentSamples) {
    std::vector<uint8_t> ram(0x4000);
    auto silent = [&]() { return PCSX::SPU::isSilentSample(ram.data(), PCSX::SPUSample::walk(ram.data(), 0x1000)); };
    auto fill = [&](int blocks, uint8_t header, uint8_t endFlags, uint8_t data) {
        for (int i = 0; i < blocks; i++) {
            uint8_t* b = ram.data() + 0x1000 + i * 16;
            std::fill(b, b + 16, data);
            b[0] = header;
            b[1] = i == blocks - 1 ? endFlags : 0;
        }
    };
    fill(1, 0x07, 0x07, 0x07);  // libspu's parking block
    EXPECT_TRUE(silent());
    fill(3, 0x40, 0x01, 0x00);  // zeros under any filter
    EXPECT_TRUE(silent());
    fill(1, 0x00, 0x07, 0x07);  // the same block at full volume is a wave
    EXPECT_FALSE(silent());
    fill(1, 0x17, 0x07, 0x00);  // quiet at first, and the filter makes it louder on every pass
    std::fill_n(ram.data() + 0x1000 + 11, 5, 0x22);
    EXPECT_FALSE(silent());
    fill(2, 0x07, 0x03, 0x07);  // quiet, but not a block looping on itself
    EXPECT_FALSE(silent());
    fill(1, 0x07, 0x01, 0x07);  // nor is a one-shot
    EXPECT_FALSE(silent());
}
