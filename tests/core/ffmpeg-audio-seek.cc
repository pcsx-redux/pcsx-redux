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

#ifndef __EMSCRIPTEN__

#include <stdint.h>
#include <string.h>

#include <string>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "support/ffmpeg-audio-file.h"
#include "support/file.h"

namespace {

using PCSX::FFmpegAudioFile;

constexpr unsigned c_frames = 44100;

// One second of 16-bit stereo PCM at 44.1 kHz, every sample distinct, wrapped in a WAV header.
std::vector<uint8_t> makePCM() {
    std::vector<uint8_t> pcm(c_frames * 4);
    for (unsigned i = 0; i < c_frames * 2; i++) {
        uint16_t v = uint16_t(i * 7 + (i >> 9));
        pcm[i * 2] = v & 0xff;
        pcm[i * 2 + 1] = v >> 8;
    }
    return pcm;
}

PCSX::IO<PCSX::File> makeWav(const std::vector<uint8_t>& pcm) {
    PCSX::IO<PCSX::File> f(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    f->writeString("RIFF");
    f->write<uint32_t>(36 + pcm.size());
    f->writeString("WAVEfmt ");
    f->write<uint32_t>(16);
    f->write<uint16_t>(1);  // PCM
    f->write<uint16_t>(2);
    f->write<uint32_t>(44100);
    f->write<uint32_t>(44100 * 4);
    f->write<uint16_t>(4);
    f->write<uint16_t>(16);
    f->writeString("data");
    f->write<uint32_t>(pcm.size());
    f->write(pcm.data(), pcm.size());
    f->rSeek(0, SEEK_SET);
    return f;
}

PCSX::IO<PCSX::File> open(PCSX::IO<PCSX::File> wav) {
    return new FFmpegAudioFile(wav, FFmpegAudioFile::Channels::Stereo, FFmpegAudioFile::Endianness::Little,
                               FFmpegAudioFile::SampleFormat::S16, 44100);
}

void expectAt(PCSX::IO<PCSX::File>& f, const std::vector<uint8_t>& pcm, size_t pos, size_t len) {
    std::vector<uint8_t> got(len);
    f->rSeek(pos, SEEK_SET);
    ASSERT_EQ(f->read(got.data(), len), ssize_t(len)) << "at " << pos;
    EXPECT_EQ(0, memcmp(got.data(), pcm.data() + pos, len)) << "at " << pos;
    EXPECT_EQ(f->rTell(), ssize_t(pos + len));
}

// 600 frames of i * 3 - 900 and 500 - i in a WavPack file, from ffmpeg.
const uint8_t c_wavpack[] = {
    0x77, 0x76, 0x70, 0x6b, 0xec, 0x00, 0x00, 0x00, 0x10, 0x04, 0x00, 0x00, 0x58, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x58, 0x02, 0x00, 0x00, 0x31, 0x18, 0xbc, 0x04, 0x9f, 0x42, 0xb2, 0xbb, 0x02, 0x01, 0x57, 0x56, 0x03, 0x02,
    0x7f, 0x7f, 0xf4, 0x0d, 0x04, 0x04, 0x8b, 0xf4, 0x8b, 0xf4, 0x59, 0xf7, 0x57, 0xf7, 0x05, 0x06, 0x21, 0x06, 0x96,
    0x03, 0x52, 0x03, 0x52, 0x04, 0x00, 0x00, 0x00, 0x00, 0x8a, 0x57, 0x00, 0x00, 0x1f, 0x98, 0x40, 0x0c, 0x06, 0x60,
    0x60, 0x80, 0x81, 0x01, 0x03, 0x0c, 0x0c, 0x30, 0x30, 0xc0, 0xc0, 0x00, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf0,
    0xdb, 0x03, 0xf8, 0x73, 0x06, 0xf0, 0x33, 0x03, 0xf8, 0x64, 0x00, 0x6f, 0x87, 0x81, 0x86, 0x0e, 0x03, 0x1a, 0x49,
    0x98, 0x20, 0xf1, 0x20, 0x89, 0x07, 0x01, 0x19, 0x20, 0x43, 0x44, 0x0e, 0x51, 0x20, 0x22, 0x43, 0x64, 0x88, 0xc8,
    0x10, 0x19, 0x22, 0x32, 0x44, 0x86, 0x88, 0x0c, 0x91, 0x21, 0x22, 0x43, 0x64, 0x88, 0xc8, 0x10, 0x19, 0x22, 0x02,
    0x00, 0x00, 0xde, 0x07, 0xf0, 0xd3, 0x03, 0xf8, 0x74, 0x00, 0x6f, 0x6a, 0x00, 0xe7, 0x00, 0x8e, 0x01, 0x18, 0xe0,
    0xc0, 0xc0, 0x18, 0x22, 0x43, 0x64, 0x88, 0xc8, 0x10, 0x79, 0x8c, 0x31, 0xcc, 0x78, 0x4c, 0x33, 0x8c, 0x19, 0x66,
    0x3c, 0x86, 0x33, 0x1c, 0xc7, 0x30, 0xc6, 0x18, 0x63, 0x8c, 0x30, 0xc6, 0x18, 0x21, 0x04, 0x00, 0x00, 0x00, 0x00,
    0x02, 0x00, 0x80, 0x53, 0x1f, 0xe9, 0x73, 0xfd, 0xa6, 0xff, 0x52, 0x19, 0x1a, 0x1a, 0x1a, 0x1a, 0x34, 0x48, 0x68,
    0x90, 0x68, 0x90, 0x68, 0xd0, 0x20, 0xa1, 0x41, 0x22, 0x00, 0x00, 0xfe, 0x0e, 0x7d, 0x0b, 0x00,
};

// Every frame of it up to the end, twice.
std::vector<uint8_t> readAll(PCSX::IO<PCSX::File>& f) {
    std::vector<uint8_t> ret[2];
    for (auto& pass : ret) {
        f->rSeek(0, SEEK_SET);
        uint8_t buffer[588];
        while (true) {
            const auto got = f->read(buffer, sizeof(buffer));
            if (got <= 0) break;
            pass.insert(pass.end(), buffer, buffer + got);
        }
    }
    EXPECT_EQ(ret[0], ret[1]);
    return ret[0];
}

}  // namespace

TEST(FFmpegAudioFile, ForwardRead) {
    auto pcm = makePCM();
    auto f = open(makeWav(pcm));
    ASSERT_FALSE(f->failed());
    expectAt(f, pcm, 0, 1024);
    expectAt(f, pcm, 100000, 4096);
}

// A backward seek decodes from the start again, without the frame, packet or resampler
// state left over from where the cursor was.
TEST(FFmpegAudioFile, BackwardSeek) {
    auto pcm = makePCM();
    auto f = open(makeWav(pcm));
    ASSERT_FALSE(f->failed());
    expectAt(f, pcm, 120000, 4096);
    expectAt(f, pcm, 400, 4096);
    expectAt(f, pcm, 4496, 1000);
    expectAt(f, pcm, 8, 16);
}

// Big endian output has the bytes of each sample reversed, and the channels in the same order.
TEST(FFmpegAudioFile, BigEndian) {
    auto pcm = makePCM();
    PCSX::IO<PCSX::File> f(new FFmpegAudioFile(makeWav(pcm), FFmpegAudioFile::Channels::Stereo,
                                               FFmpegAudioFile::Endianness::Big, FFmpegAudioFile::SampleFormat::S16,
                                               44100));
    ASSERT_FALSE(f->failed());
    for (size_t i = 0; i < pcm.size(); i += 2) std::swap(pcm[i], pcm[i + 1]);
    expectAt(f, pcm, 0, 1024);
    expectAt(f, pcm, 1024, 3);
    expectAt(f, pcm, 1027, 4096);
}

// This demuxer counts the blocks it gave, and can't be sent back by a position in the file.
TEST(FFmpegAudioFile, WavPack) {
    PCSX::IO<PCSX::File> file(new PCSX::BufferFile(const_cast<uint8_t*>(c_wavpack), sizeof(c_wavpack)));
    auto f = open(file);
    ASSERT_FALSE(f->failed());
    const auto got = readAll(f);
    ASSERT_EQ(got.size(), 600u * 4);
    for (int i = 0; i < 600; i++) {
        int16_t frame[2];
        memcpy(frame, got.data() + i * 4, 4);
        ASSERT_EQ(frame[0], i * 3 - 900) << i;
        ASSERT_EQ(frame[1], 500 - i) << i;
    }
}

// IMA ADPCM. A packet has as many blocks as fit 4096 bytes, and each of them is a frame.
TEST(FFmpegAudioFile, SeveralFramesInAPacket) {
    constexpr unsigned c_blocks = 20, c_blockSize = 256, c_samples = (c_blockSize - 4) * 2 + 1;
    PCSX::IO<PCSX::File> file(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    file->writeString("RIFF");
    file->write<uint32_t>(40 + c_blocks * c_blockSize);
    file->writeString("WAVEfmt ");
    file->write<uint32_t>(20);
    file->write<uint16_t>(0x11);
    file->write<uint16_t>(1);
    file->write<uint32_t>(44100);
    file->write<uint32_t>(44100 * c_blockSize / c_samples);
    file->write<uint16_t>(c_blockSize);
    file->write<uint16_t>(4);
    file->write<uint16_t>(2);
    file->write<uint16_t>(c_samples);
    file->writeString("data");
    file->write<uint32_t>(c_blocks * c_blockSize);
    // A block starts with its first sample, and stays there with the smallest step and no change.
    for (unsigned i = 0; i < c_blocks; i++) {
        file->write<uint32_t>(i * 100);
        file->writeString(std::string(c_blockSize - 4, '\0'));
    }
    file->rSeek(0, SEEK_SET);
    auto f = open(file);
    ASSERT_FALSE(f->failed());
    const auto got = readAll(f);
    ASSERT_EQ(got.size(), c_blocks * c_samples * 4);
    int16_t last = -1;
    for (unsigned i = 0; i < c_blocks * c_samples; i++) {
        int16_t sample;
        memcpy(&sample, got.data() + i * 4, 2);
        if (i % c_samples) {
            ASSERT_EQ(sample, last) << i;
        } else {
            ASSERT_GT(sample, last) << i;
        }
        last = sample;
    }
}

// The resampler holds the last few frames back until it's told that there are no more.
TEST(FFmpegAudioFile, EndOfAResampledFile) {
    PCSX::IO<PCSX::File> f(new FFmpegAudioFile(makeWav(makePCM()), FFmpegAudioFile::Channels::Stereo,
                                               FFmpegAudioFile::Endianness::Little, FFmpegAudioFile::SampleFormat::S16,
                                               88200));
    ASSERT_FALSE(f->failed());
    EXPECT_EQ(readAll(f).size(), c_frames * 2 * 4);
    EXPECT_EQ(f->size(), c_frames * 2 * 4);
}

// A file that did not open reads as an error, not as a decoder crash.
TEST(FFmpegAudioFile, FailedOpenReads) {
    PCSX::IO<PCSX::File> junk(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    junk->writeString("this is not audio at all, not even a little bit");
    junk->rSeek(0, SEEK_SET);
    auto f = open(junk);
    ASSERT_TRUE(f->failed());
    uint8_t b[16];
    EXPECT_EQ(f->read(b, sizeof(b)), -1);
}

// dup() opens the same stream at the same output rate.
TEST(FFmpegAudioFile, DupKeepsFrequency) {
    auto pcm = makePCM();
    auto f = open(makeWav(pcm));
    ASSERT_FALSE(f->failed());
    PCSX::IO<PCSX::File> d(f->dup());
    ASSERT_FALSE(d->failed());
    EXPECT_EQ(d->size(), f->size());
}

#endif
