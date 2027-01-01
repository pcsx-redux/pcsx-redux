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
