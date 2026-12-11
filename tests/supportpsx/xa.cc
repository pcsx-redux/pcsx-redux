/*
 * Tests for supportpsx/xa: XA-ADPCM audio sectors, written and decoded back.
 *
 * A sine goes through the writer in each of the four sample layouts and comes
 * back through ADPCM::Decoder, so the subheader, the sound group layout and the
 * order the samples are taken in are all checked against the decoder, not
 * against the writer's own arithmetic.
 */

#include "supportpsx/xa.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <numbers>
#include <vector>

#include "gtest/gtest.h"
#include "supportpsx/adpcm.h"
#include "supportpsx/iec-60908b.h"

namespace {

struct Mode {
    unsigned channels, rate, bits;
    uint8_t coding;
    unsigned frames;  // a sector's worth of sample frames
    int tolerance;    // the most a decoded sample may be off its input
};

// A sine a channel, at different pitches, so a swapped or misplaced channel shows.
std::vector<int16_t> sine(unsigned channels, unsigned rate, size_t frames) {
    std::vector<int16_t> pcm(frames * channels);
    for (size_t i = 0; i < frames; i++) {
        for (unsigned c = 0; c < channels; c++) {
            const double hz = c ? 660.0 : 440.0;
            pcm[i * channels + c] = static_cast<int16_t>(lrint(12000.0 * sin(2.0 * std::numbers::pi * hz * i / rate)));
        }
    }
    return pcm;
}

void checkMode(const Mode &mode) {
    PCSX::XA::Settings settings;
    settings.channels = mode.channels;
    settings.rate = mode.rate;
    settings.bits = mode.bits;
    settings.fileNumber = 1;
    settings.channelNumber = 5;
    ASSERT_EQ(PCSX::XA::check(settings), "");
    EXPECT_EQ(PCSX::XA::codingInfo(settings), mode.coding);
    PCSX::XA::Writer writer(settings);
    ASSERT_EQ(writer.framesPerSector(), mode.frames);

    constexpr unsigned c_sectors = 4;
    const auto pcm = sine(mode.channels, mode.rate, size_t(c_sectors) * mode.frames);
    std::vector<uint8_t> out(c_sectors * PCSX::IEC60908b::FRAMESIZE_RAW);
    for (unsigned n = 0; n < c_sectors; n++) {
        writer.writeSector(std::span(pcm).subspan(n * mode.frames * mode.channels), PCSX::IEC60908b::MSF(150 + n),
                           out.data() + n * PCSX::IEC60908b::FRAMESIZE_RAW, n == c_sectors - 1);
    }

    PCSX::ADPCM::Decoder decoder;
    std::vector<int16_t> decoded;
    for (unsigned n = 0; n < c_sectors; n++) {
        const uint8_t *sector = out.data() + n * PCSX::IEC60908b::FRAMESIZE_RAW;
        EXPECT_EQ(memcmp(sector, PCSX::IEC60908b::SYNC, sizeof(PCSX::IEC60908b::SYNC)), 0);
        EXPECT_EQ(sector[12], 0x00);
        EXPECT_EQ(sector[13], 0x02);
        EXPECT_EQ(sector[14], n);  // BCD, under 10
        EXPECT_EQ(sector[15], 2);
        const uint8_t subMode = n == c_sectors - 1 ? 0xe4 : 0x64;  // audio, Form 2, real time, and EOF at the end
        const uint8_t subheader[8] = {1, 5, subMode, mode.coding, 1, 5, subMode, mode.coding};
        EXPECT_EQ(memcmp(sector + 16, subheader, 8), 0) << "sector " << n;
        PCSX::IEC60908b::SubHeaders sub;
        EXPECT_TRUE(sub.fromBuffer(sector + 16));
        EXPECT_TRUE(sub.isAudio() && sub.isForm2() && sub.isRealTime());

        // The EDC is the one the sector's own bytes give, and the Form 2 padding stays zero.
        std::vector<uint8_t> copy(sector, sector + PCSX::IEC60908b::FRAMESIZE_RAW);
        memset(copy.data() + 2348, 0, 4);
        PCSX::IEC60908b::computeEDCECC(copy.data());
        EXPECT_EQ(memcmp(copy.data(), sector, PCSX::IEC60908b::FRAMESIZE_RAW), 0) << "sector " << n;
        for (unsigned i = 24 + 18 * 128; i < 2348; i++) EXPECT_EQ(sector[i], 0) << "sector " << n << " byte " << i;

        for (unsigned g = 0; g < 18; g++) {
            int16_t samples[224];
            const unsigned got = decoder.decodeXASoundGroup(sector + 24 + g * 128, samples, mode.bits, mode.channels);
            decoded.insert(decoded.end(), samples, samples + got);
        }
    }

    ASSERT_EQ(decoded.size(), pcm.size());
    int worst = 0;
    for (size_t i = 0; i < pcm.size(); i++) worst = std::max(worst, abs(decoded[i] - pcm[i]));
    EXPECT_LE(worst, mode.tolerance);
}

}  // namespace

// The bounds are about twice the worst error measured on these sines, out of an amplitude of 12000: at 4 bits,
// 120 mono at 37800 Hz and 251 stereo at 18900 Hz; at 8 bits, 13 and 12. A swapped channel, a misplaced sound
// group or the wrong sample width is off by thousands.
TEST(XA, fourBitMonoDecodesBackToTheSine) { checkMode({1, 37800, 4, 0x00, 4032, 500}); }
TEST(XA, fourBitStereoDecodesBackToTheSine) { checkMode({2, 18900, 4, 0x05, 2016, 500}); }
TEST(XA, eightBitMonoDecodesBackToTheSine) { checkMode({1, 18900, 8, 0x14, 2016, 32}); }
TEST(XA, eightBitStereoDecodesBackToTheSine) { checkMode({2, 37800, 8, 0x11, 1008, 32}); }

TEST(XA, theEndOfFileCanBeMarkedOnceTheStreamHasEnded) {
    PCSX::XA::Settings settings;
    PCSX::XA::Writer writer(settings);
    const auto pcm = sine(2, 37800, 100);  // short: the rest of the sector is silence
    std::vector<uint8_t> sector(PCSX::IEC60908b::FRAMESIZE_RAW), marked;
    writer.writeSector(pcm, PCSX::IEC60908b::MSF(150), sector.data());
    EXPECT_EQ(sector[18], 0x64);
    EXPECT_EQ(sector[22], 0x64);
    marked = sector;
    PCSX::XA::Writer::markEndOfFile(marked.data());
    EXPECT_EQ(marked[18], 0xe4);
    EXPECT_EQ(marked[22], 0xe4);
    // Only the submode and the EDC change.
    for (unsigned i = 0; i < 2348; i++) {
        if (i != 18 && i != 22) {
            EXPECT_EQ(marked[i], sector[i]) << "byte " << i;
        }
    }
    EXPECT_NE(memcmp(marked.data() + 2348, sector.data() + 2348, 4), 0);

    // The same sector written as the last one from the start is the same bytes.
    PCSX::XA::Writer again(settings);
    std::vector<uint8_t> last(PCSX::IEC60908b::FRAMESIZE_RAW);
    again.writeSector(pcm, PCSX::IEC60908b::MSF(150), last.data(), true);
    EXPECT_EQ(last, marked);
}

TEST(XA, settingsTheDecoderCannotPlayAreRefused) {
    PCSX::XA::Settings settings;
    EXPECT_EQ(PCSX::XA::check(settings), "");
    settings.channels = 3;
    EXPECT_NE(PCSX::XA::check(settings), "");
    settings.channels = 1;
    settings.rate = 44100;
    EXPECT_NE(PCSX::XA::check(settings), "");
    settings.rate = 18900;
    settings.bits = 16;
    EXPECT_NE(PCSX::XA::check(settings), "");
}
