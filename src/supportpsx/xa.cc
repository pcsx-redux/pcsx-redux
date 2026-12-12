/*

MIT License

Copyright (c) 2026 PCSX-Redux authors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

*/

#include "supportpsx/xa.h"

#include <string.h>

#include <algorithm>

#include "fmt/format.h"

namespace {

constexpr unsigned c_soundGroups = 18;
constexpr unsigned c_soundGroupSize = 128;

// Sample frames in one sound group: 8 units of 28 samples at 4 bits, 4 at 8 bits, shared by the channels.
unsigned framesPerGroup(const PCSX::XA::Settings &settings) {
    return (settings.bits == 8 ? 112 : 224) / settings.channels;
}

}  // namespace

std::string PCSX::XA::check(const Settings &settings) {
    if (settings.channels != 1 && settings.channels != 2) return "XA audio is mono or stereo";
    if (settings.rate != 37800 && settings.rate != 18900) return "XA audio is at 37800 or 18900 Hz";
    if (settings.bits != 4 && settings.bits != 8) return "XA audio is 4 or 8 bits a sample";
    return {};
}

uint8_t PCSX::XA::codingInfo(const Settings &settings) {
    return static_cast<uint8_t>((settings.channels == 2 ? 0x01 : 0) | (settings.rate == 18900 ? 0x04 : 0) |
                                (settings.bits == 8 ? 0x10 : 0));
}

unsigned PCSX::XA::framesPerSector(const Settings &settings) { return c_soundGroups * framesPerGroup(settings); }

PCSX::XA::Writer::Writer(const Settings &settings)
    : m_settings(settings), m_framesPerSector(XA::framesPerSector(settings)) {
    m_encoder.reset(ADPCM::Encoder::Mode::XA);
}

void PCSX::XA::Writer::writeSector(std::span<const int16_t> pcm, IEC60908b::MSF msf, uint8_t *sector, bool eof) {
    const unsigned channels = m_settings.channels;
    const unsigned samplesPerGroup = framesPerGroup(m_settings) * channels;
    const auto mode = m_settings.bits == 8 ? ADPCM::Encoder::XAMode::EightBits : ADPCM::Encoder::XAMode::FourBits;

    memset(sector, 0, IEC60908b::FRAMESIZE_RAW);
    memcpy(sector, IEC60908b::SYNC, sizeof(IEC60908b::SYNC));
    msf.toBCD(sector + 12);
    sector[15] = 2;
    IEC60908b::SubHeaders sub;
    sub.fileNumber = m_settings.fileNumber;
    sub.channelNumber = m_settings.channelNumber;
    // Audio, Form 2, real time.
    sub.subMode = 0x64 | (eof ? 0x80 : 0);
    sub.codingInfo = codingInfo(m_settings);
    sub.toBuffer(sector + 16);

    int16_t group[224];
    size_t at = 0;
    for (unsigned g = 0; g < c_soundGroups; g++) {
        for (unsigned s = 0; s < samplesPerGroup; s++, at++) group[s] = at < pcm.size() ? pcm[at] : 0;
        m_encoder.processXABlock(group, sector + 24 + g * c_soundGroupSize, mode, channels);
    }
    IEC60908b::computeEDCECC(sector);
}

void PCSX::XA::Writer::markEndOfFile(uint8_t *sector) {
    sector[18] |= 0x80;
    sector[22] |= 0x80;
    IEC60908b::computeEDCECC(sector);
}

std::string PCSX::XA::encodeStream(const StreamSettings &settings, std::span<const std::vector<int16_t>> tracks,
                                   std::vector<uint8_t> &sectors) {
    const Settings &audio = settings.audio;
    if (auto error = check(audio); !error.empty()) return error;
    const unsigned speed = settings.speed;
    if (speed != 1 && speed != 2) return "the speed is 1 or 2";
    const unsigned frames = framesPerSector(audio);
    // The drive reads 75 * speed sectors a second, and each track plays `rate` frames of them a second.
    if ((75 * speed * frames) % audio.rate) {
        return fmt::format("{}-bit {} at {} Hz, read at speed {}, does not come round in a whole number of sectors",
                           audio.bits, audio.channels == 2 ? "stereo" : "mono", audio.rate, speed);
    }
    const unsigned stride = 75 * speed * frames / audio.rate;
    const size_t count = tracks.size();
    if (count == 0) return "an XA stream has at least one track";
    if (count > stride) {
        return fmt::format("{} tracks do not fit: {}-bit {} at {} Hz, read at speed {}, interleaves {} tracks at most",
                           count, audio.bits, audio.channels == 2 ? "stereo" : "mono", audio.rate, speed, stride);
    }
    if (audio.channelNumber + count - 1 > 31) {
        return fmt::format("{} tracks from channel {} go past channel 31", count, audio.channelNumber);
    }

    const size_t perSector = size_t(frames) * audio.channels;
    std::vector<size_t> lengths(count);  // in sectors
    size_t groups = 0;
    for (size_t i = 0; i < count; i++) {
        lengths[i] = (tracks[i].size() + perSector - 1) / perSector;
        groups = std::max(groups, lengths[i]);
    }
    if (groups == 0) return "no track of the XA stream has any sound";

    std::vector<Writer> writers;
    writers.reserve(count);
    for (size_t i = 0; i < count; i++) {
        Settings track = audio;
        track.channelNumber = static_cast<uint8_t>(audio.channelNumber + i);
        writers.emplace_back(track);
    }

    const size_t first = sectors.size();
    const size_t total = groups * stride;
    sectors.resize(first + total * IEC60908b::FRAMESIZE_RAW, 0);
    for (size_t lba = 0; lba < total; lba++) {
        uint8_t *sector = sectors.data() + first + lba * IEC60908b::FRAMESIZE_RAW;
        const size_t slot = lba % stride, group = lba / stride;
        const IEC60908b::MSF msf(static_cast<uint32_t>(lba + 150));
        if (slot < count && group < lengths[slot]) {
            writers[slot].writeSector(std::span(tracks[slot]).subspan(group * perSector), msf, sector);
            if (group == lengths[slot] - 1) Writer::markEndOfFile(sector);
            continue;
        }
        // Form 2 and nothing else, on the channel a track in this slot would have.
        memcpy(sector, IEC60908b::SYNC, sizeof(IEC60908b::SYNC));
        msf.toBCD(sector + 12);
        sector[15] = 2;
        const size_t channel = audio.channelNumber + slot;
        IEC60908b::SubHeaders sub;
        sub.fileNumber = audio.fileNumber;
        sub.channelNumber = channel < 32 ? static_cast<uint8_t>(channel) : 0;
        sub.subMode = 0x20;
        sub.codingInfo = 0;
        sub.toBuffer(sector + 16);
        IEC60908b::computeEDCECC(sector);
    }
    return {};
}
