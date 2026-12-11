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
    return "not implemented";
}
