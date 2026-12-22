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

namespace {

constexpr size_t c_raw = PCSX::IEC60908b::FRAMESIZE_RAW;

// A sine at `hz` on the left, and an octave up on the right.
std::vector<int16_t> tone(unsigned channels, unsigned rate, size_t frames, double hz) {
    std::vector<int16_t> pcm(frames * channels);
    for (size_t i = 0; i < frames; i++) {
        for (unsigned c = 0; c < channels; c++) {
            pcm[i * channels + c] =
                static_cast<int16_t>(lrint(10000.0 * sin(2.0 * std::numbers::pi * hz * (c + 1) * i / rate)));
        }
    }
    return pcm;
}

// The sector's header is LBA `lba` in Mode 2, both copies of its subheader agree, and its EDC is its own.
void checkFrame(const uint8_t *sector, unsigned lba) {
    EXPECT_EQ(memcmp(sector, PCSX::IEC60908b::SYNC, sizeof(PCSX::IEC60908b::SYNC)), 0) << "sector " << lba;
    uint8_t msf[3];
    PCSX::IEC60908b::MSF(lba + 150).toBCD(msf);
    EXPECT_EQ(memcmp(sector + 12, msf, 3), 0) << "sector " << lba;
    EXPECT_EQ(sector[15], 2) << "sector " << lba;
    PCSX::IEC60908b::SubHeaders sub;
    EXPECT_TRUE(sub.fromBuffer(sector + 16)) << "sector " << lba;
    std::vector<uint8_t> copy(sector, sector + c_raw);
    memset(copy.data() + 2348, 0, 4);
    PCSX::IEC60908b::computeEDCECC(copy.data());
    EXPECT_EQ(memcmp(copy.data(), sector, c_raw), 0) << "sector " << lba;
}

// A Form 2 sector of zeroes, neither audio nor real time.
void checkFiller(const uint8_t *sector, unsigned lba, uint8_t file, uint8_t channel) {
    checkFrame(sector, lba);
    const uint8_t subheader[8] = {file, channel, 0x20, 0, file, channel, 0x20, 0};
    EXPECT_EQ(memcmp(sector + 16, subheader, 8), 0) << "sector " << lba;
    for (unsigned i = 24; i < 2348; i++) {
        if (sector[i]) {
            ADD_FAILURE() << "sector " << lba << " byte " << i << " is " << int(sector[i]);
            break;
        }
    }
}

}  // namespace

// Two tracks of 4-bit stereo at 37800 Hz, read at double speed: a sector of each track every 8 sectors.
TEST(XA, aStreamInterleavesItsTracksAndDecodesBackToThem) {
    PCSX::XA::StreamSettings settings;
    settings.audio.fileNumber = 1;
    settings.audio.channelNumber = 3;
    const unsigned frames = PCSX::XA::framesPerSector(settings.audio);
    ASSERT_EQ(frames, 2016u);
    constexpr unsigned c_stride = 8;
    const uint8_t coding = PCSX::XA::codingInfo(settings.audio);
    // 3 and a half sectors, and 1 and a bit: 4 groups and 2.
    const std::vector<std::vector<int16_t>> tracks = {tone(2, 37800, 3 * frames + frames / 2, 440.0),
                                                      tone(2, 37800, frames + 10, 300.0)};
    const unsigned lengths[2] = {4, 2};
    std::vector<uint8_t> out;
    ASSERT_EQ(PCSX::XA::encodeStream(settings, tracks, out), "");
    ASSERT_EQ(out.size(), 4 * c_stride * c_raw);

    PCSX::ADPCM::Decoder decoders[2];
    std::vector<int16_t> decoded[2];
    for (unsigned lba = 0; lba < 4 * c_stride; lba++) {
        const uint8_t *sector = out.data() + lba * c_raw;
        const unsigned slot = lba % c_stride, group = lba / c_stride;
        const uint8_t channel = 3 + slot;
        if (slot >= 2 || group >= lengths[slot]) {
            checkFiller(sector, lba, 1, channel);
            continue;
        }
        checkFrame(sector, lba);
        const uint8_t subMode = group == lengths[slot] - 1 ? 0xe4 : 0x64;
        const uint8_t subheader[8] = {1, channel, subMode, coding, 1, channel, subMode, coding};
        EXPECT_EQ(memcmp(sector + 16, subheader, 8), 0) << "sector " << lba;
        for (unsigned g = 0; g < 18; g++) {
            int16_t samples[224];
            const unsigned got = decoders[slot].decodeXASoundGroup(sector + 24 + g * 128, samples, 4, 2);
            decoded[slot].insert(decoded[slot].end(), samples, samples + got);
        }
    }
    for (unsigned t = 0; t < 2; t++) {
        ASSERT_EQ(decoded[t].size(), size_t(lengths[t]) * frames * 2) << "track " << t;
        int worst = 0;
        for (size_t i = 0; i < tracks[t].size(); i++) worst = std::max(worst, abs(decoded[t][i] - tracks[t][i]));
        EXPECT_LE(worst, 500) << "track " << t;
    }
}

// The stride is 75 * speed * framesPerSector() / rate, a whole number for every setting the drive plays.
TEST(XA, aStreamIsWholeGroupsForEverySetting) {
    struct Case {
        unsigned channels, rate, bits, speed, stride;
    };
    const Case cases[] = {
        {1, 37800, 4, 2, 16}, {2, 37800, 4, 2, 8},  {1, 37800, 8, 2, 8},  {2, 37800, 8, 2, 4},
        {1, 18900, 4, 2, 32}, {2, 18900, 4, 2, 16}, {1, 18900, 8, 2, 16}, {2, 18900, 8, 2, 8},
        {1, 37800, 4, 1, 8},  {2, 37800, 4, 1, 4},  {1, 37800, 8, 1, 4},  {2, 37800, 8, 1, 2},
        {1, 18900, 4, 1, 16}, {2, 18900, 4, 1, 8},  {1, 18900, 8, 1, 8},  {2, 18900, 8, 1, 4},
    };
    for (const auto &c : cases) {
        PCSX::XA::StreamSettings settings;
        settings.audio.channels = c.channels;
        settings.audio.rate = c.rate;
        settings.audio.bits = c.bits;
        settings.speed = c.speed;
        const std::vector<std::vector<int16_t>> tracks = {
            tone(c.channels, c.rate, PCSX::XA::framesPerSector(settings.audio), 440.0)};
        std::vector<uint8_t> out;
        const auto what = ::testing::Message()
                          << c.channels << " channels, " << c.rate << " Hz, " << c.bits << " bits, speed " << c.speed;
        ASSERT_EQ(PCSX::XA::encodeStream(settings, tracks, out), "") << what;
        ASSERT_EQ(out.size(), c.stride * c_raw) << what;
        EXPECT_EQ(out[18], 0xe4) << what;
        for (unsigned lba = 1; lba < c.stride; lba++) checkFiller(out.data() + lba * c_raw, lba, 0, lba);
    }
}

TEST(XA, aStreamTrackWithoutSoundOnlyGetsFillers) {
    PCSX::XA::StreamSettings settings;
    settings.audio.channelNumber = 30;  // the filler past channel 31 goes on channel 0
    const std::vector<std::vector<int16_t>> tracks = {tone(2, 37800, 3000, 440.0), {}};
    std::vector<uint8_t> out;
    ASSERT_EQ(PCSX::XA::encodeStream(settings, tracks, out), "");
    ASSERT_EQ(out.size(), 2 * 8 * c_raw);
    for (unsigned lba = 0; lba < 16; lba++) {
        const unsigned slot = lba % 8;
        if (lba == 0 || lba == 8) {
            EXPECT_EQ(out[lba * c_raw + 18], lba == 8 ? 0xe4 : 0x64);
            EXPECT_EQ(out[lba * c_raw + 17], 30);
            continue;
        }
        checkFiller(out.data() + lba * c_raw, lba, 0, 30 + slot < 32 ? 30 + slot : 0);
    }
}

TEST(XA, streamsThatCannotBeWrittenAreRefused) {
    PCSX::XA::StreamSettings settings;
    const auto pcm = tone(2, 37800, 100, 440.0);
    const std::vector<uint8_t> before = {1, 2, 3};
    auto refused = [&](std::span<const std::vector<int16_t>> tracks) {
        std::vector<uint8_t> out = before;
        const auto error = PCSX::XA::encodeStream(settings, tracks, out);
        if (!error.empty()) {
            EXPECT_EQ(out, before);  // left as it was
        } else {
            // appended to
            EXPECT_TRUE(out.size() >= before.size() && std::equal(before.begin(), before.end(), out.begin()));
            EXPECT_EQ((out.size() - before.size()) % c_raw, 0u);
        }
        return !error.empty();
    };
    const std::vector<std::vector<int16_t>> eight(8, pcm), nine(9, pcm), three(3, pcm), none, empty(2);
    EXPECT_FALSE(refused(eight));  // a whole group of 8
    EXPECT_TRUE(refused(nine));    // more tracks than a group has sectors
    EXPECT_TRUE(refused(none));
    EXPECT_TRUE(refused(empty));  // no sound in any track
    settings.audio.channelNumber = 29;
    EXPECT_FALSE(refused(three));  // channels 29 to 31
    settings.audio.channelNumber = 30;
    EXPECT_TRUE(refused(three));  // channel 32 is past the subheader's
    settings.audio.channelNumber = 0;
    settings.speed = 4;
    EXPECT_TRUE(refused(three));
    settings.speed = 2;
    settings.audio.rate = 44100;  // no setting the decoder plays leaves the stride a fraction
    EXPECT_TRUE(refused(three));
}
